#include <ORGModuleServices/ShaderCompiler.h>
#include <ORGModuleServices/PathText.h>
#include <ORGModuleServices/ShaderReflection.h>
#include "CompletionFlight.h"
#include <rhi_shader_abi.h> // not rhi.h: on Linux its Win32 adapter clashes with DXC's
#include <BasicTelemetry/Tracy.h>

#if defined(_WIN32)
#include <Windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <oaidl.h>
#include <dxcapi.h>
#include <wrl/client.h>
#else
#include <dlfcn.h>
#include <dxcapi.h>
#include <unistd.h>
#endif

#include <fstream>
#include <iterator>
#include <memory>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace org::services {
namespace {
#if defined(_WIN32)
using Microsoft::WRL::ComPtr;
using ModuleHandle = HMODULE;
constexpr const wchar_t* kCompilerLibrary = L"dxcompiler.dll";
constexpr const wchar_t* kValidatorLibrary = L"dxil.dll";

ModuleHandle OpenLibrary(const std::filesystem::path& path) noexcept { return LoadLibraryW(path.c_str()); }
void CloseLibrary(ModuleHandle module) noexcept { if (module) FreeLibrary(module); }
void* LibrarySymbol(ModuleHandle module, const char* name) noexcept { return reinterpret_cast<void*>(GetProcAddress(module, name)); }
std::filesystem::path LibraryPath(ModuleHandle module) {
    wchar_t path[MAX_PATH]{};
    return module && GetModuleFileNameW(module, path, MAX_PATH) ? std::filesystem::path(path) : std::filesystem::path{};
}
// The module this library is linked into (a DLL host keeps DXC beside itself, not the executable).
std::filesystem::path OwnModulePath(const void* address) {
    HMODULE ownModule{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &ownModule)) return {};
    return LibraryPath(ownModule);
}
#else
// WinAdapter.h's CComPtr with the WRL ComPtr spelling this file uses.
template<class T> class ComPtr : public CComPtr<T> {
public:
    T* Get() const noexcept { return this->p; }
    void Reset() noexcept { this->Release(); }
};
using ModuleHandle = void*;
constexpr const char* kCompilerLibrary = "libdxcompiler.so";
// SPIR-V needs no validator, and DXIL is only consumed by D3D12.
constexpr const char* kValidatorLibrary = "libdxil.so";

ModuleHandle OpenLibrary(const std::filesystem::path& path) noexcept { return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }
void CloseLibrary(ModuleHandle module) noexcept { if (module) dlclose(module); }
void* LibrarySymbol(ModuleHandle module, const char* name) noexcept { return dlsym(module, name); }
std::filesystem::path AddressPath(const void* address) {
    Dl_info info{};
    return dladdr(address, &info) && info.dli_fname ? std::filesystem::path(info.dli_fname) : std::filesystem::path{};
}
std::filesystem::path LibraryPath(ModuleHandle module) {
    void* symbol = module ? dlsym(module, "DxcCreateInstance") : nullptr;
    return symbol ? AddressPath(symbol) : std::filesystem::path{};
}
std::filesystem::path OwnModulePath(const void* address) {
    // dladdr names the executable by argv[0]; /proc/self/exe is the real path.
    auto path = AddressPath(address);
    if (path.empty() || !path.has_parent_path()) {
        std::error_code ec;
        path = std::filesystem::read_symlink("/proc/self/exe", ec);
    }
    return path;
}
#endif
// The compiler's identity, without reading its whole file. Paths and write times are left out: copying the
// same compiler somewhere else must not invalidate anything.
std::string LibraryIdentity(ModuleHandle module) {
    if (!module) return {};
#if defined(_WIN32)
    const auto* base = reinterpret_cast<const std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return {};
    char text[64]{};
    std::snprintf(text, sizeof(text), "%08lx:%08lx:%08lx", static_cast<unsigned long>(nt->FileHeader.TimeDateStamp),
        static_cast<unsigned long>(nt->OptionalHeader.SizeOfImage), static_cast<unsigned long>(nt->OptionalHeader.CheckSum));
    return text;
#else
    // ELF has no such header fields, so this hashes the file. It runs once per compiler.
    std::ifstream stream(LibraryPath(module), std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return HashShaderText(bytes).ToHex();
#endif
}

// Reads includes through the store, so every path DXC asks for is recorded, including those that do not exist.
// DXC tries the including file's folder and then each -I folder, and moves on when this returns a failure.
class StoreIncludeHandler final : public IDxcIncludeHandler {
public:
    StoreIncludeHandler(IDxcUtils& utils, ShaderIncludeTracker& includes, std::span<const std::filesystem::path> bases,
        std::span<const ShaderIncludePrefix> prefixes) : utils_(utils), includes_(includes), bases_(bases), prefixes_(prefixes) {}
    virtual ~StoreIncludeHandler() = default;
    // This object lives on the stack for one Compile call.
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (!object) return E_POINTER;
        if (id == __uuidof(IDxcIncludeHandler) || id == __uuidof(IUnknown)) { *object = static_cast<IDxcIncludeHandler*>(this); return S_OK; }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR fileName, IDxcBlob** source) override {
        if (!source) return E_POINTER;
        *source = nullptr;
        std::filesystem::path path(fileName);
        // A virtual prefix reads the module's or host's folder instead; the tracker records the file actually read.
        // Which folder it names is a fact of the variant's record. Without prefixes the variant's key says so.
        if (!prefixes_.empty()) {
            for (const auto& fact : ShaderIncludePrefixFacts(path, bases_)) includes_.NoteFact(fact, ShaderIncludePrefixFact(fact, prefixes_));
            if (auto redirected = RedirectShaderInclude(path, bases_, prefixes_)) path = std::move(*redirected);
        }
        const auto* bytes = includes_.Open(path);
        if (!bytes) return E_FAIL;
        ComPtr<IDxcBlobEncoding> blob;
        const HRESULT result = utils_.CreateBlob(bytes->data(), static_cast<UINT32>(bytes->size()), DXC_CP_UTF8, &blob);
        if (FAILED(result)) return result;
        *source = blob.Detach();
        return S_OK;
    }
private:
    IDxcUtils& utils_;
    ShaderIncludeTracker& includes_;
    std::span<const std::filesystem::path> bases_;
    std::span<const ShaderIncludePrefix> prefixes_;
};

// A compile's arguments, in the order DXC receives them. Only "shared" and "extra" must match for two variants to
// share an artifact: defines and include folders have already done their work once the text is preprocessed.
struct CompileArguments {
    std::vector<std::wstring> shared;
    std::vector<std::wstring> perVariant;
    std::vector<std::wstring> extra;
    std::wstring rootName;
    // Not passed to DXC: the include handler's virtual prefixes, the include folders they are relative to, and their key text.
    std::vector<std::filesystem::path> includeBases;
    std::vector<ShaderIncludePrefix> includePrefixes;
    std::vector<std::wstring> includePrefixKey;
};

CompileArguments BuildArguments(const ShaderCompileRequest& request) {
    CompileArguments arguments;
    auto& shared = arguments.shared;
    shared.emplace_back(L"-E"); shared.push_back(request.entryPoint); shared.emplace_back(L"-T"); shared.push_back(request.target);
    shared.emplace_back(L"-HV"); shared.push_back(request.languageVersion.empty() ? std::wstring(L"2021") : request.languageVersion);
    if (request.warningsAsErrors) shared.emplace_back(L"-WX");
    // SPIR-V gets -Zi's OpSource (every file's text embedded) and OpLine, which Nsight and RenderDoc
    // read; -Qembed_debug is the DXIL container's equivalent. Not -fspv-debug=vulkan[-with-source]:
    // its DebugValues keep dead loads alive, which changes the resources a stage uses, and DXC 1.9's
    // validator rejects some of its scopes against the embedded text.
    if (request.debugInfo) {
        shared.emplace_back(L"-Zi");
        if (request.format == ShaderBinaryFormat::Dxil) shared.emplace_back(L"-Qembed_debug");
    }
    // Same SPIR-V ABI as BasicRHI's Vulkan backend expects (descriptor-heap bindings, DX layout).
    if (request.format == ShaderBinaryFormat::Spirv) rhi::AppendVulkanDxcSpirvArguments(shared);
    for (const auto& define : request.defines) arguments.perVariant.push_back(L"-D" + define.name + (define.value.empty() ? L"" : L"=" + define.value));
    for (const auto& directory : request.includeDirectories) { arguments.perVariant.emplace_back(L"-I"); arguments.perVariant.push_back(directory.wstring()); }
    arguments.extra = request.arguments;
    // The positional argument names the main file for diagnostics, debug info and relative includes.
    arguments.rootName = PathFromText(request.sourceName).wstring();
    if (!request.includePrefixes.empty()) {
        arguments.includeBases = request.includeDirectories;
        arguments.includePrefixes = request.includePrefixes;
        for (const auto& entry : request.includePrefixes)
            arguments.includePrefixKey.push_back(std::wstring(entry.prefix.begin(), entry.prefix.end()) + L"=" + entry.directory.generic_wstring());
    }
    return arguments;
}

// In a variant's key in place of the include prefixes: the record's facts hold the ones its includes start with.
constexpr std::string_view kIncludePrefixesAreFacts = "include-prefixes-are-facts";

std::function<std::string(std::string_view)> FactsOf(const CompileArguments& arguments) {
    if (arguments.includePrefixes.empty()) return {};
    return [&arguments](std::string_view name) { return ShaderIncludePrefixFact(name, arguments.includePrefixes); };
}

void AddList(ShaderKeyBuilder& key, const std::vector<std::wstring>& list) {
    key.Add(static_cast<uint64_t>(list.size()));
    for (const auto& item : list) key.Add(std::wstring_view(item));
}
}

class ShaderCompiler::Impl {
public:
    Impl(const std::filesystem::path& cacheDirectory, const std::filesystem::path& compilerDirectory, std::shared_ptr<ShaderStore> store) : store_(std::move(store)) {
        if (!store_) {
            ShaderStoreOptions options;
            options.sourceRoot = ".";
            options.cacheDirectory = cacheDirectory;
            options.persistent = !cacheDirectory.empty();
            store_ = std::make_shared<ShaderStore>(std::move(options));
        }
        if (!compilerDirectory.empty()) {
            // The validator first: dxcompiler resolves it by basename.
            validatorModule_ = OpenLibrary(compilerDirectory / kValidatorLibrary);
            module_ = OpenLibrary(compilerDirectory / kCompilerLibrary);
            if (!module_ && validatorModule_) { CloseLibrary(validatorModule_); validatorModule_ = nullptr; }
        }
        if (!module_) module_ = OpenLibrary(kCompilerLibrary);
        if (!module_) {
            if (const auto ownPath = OwnModulePath(reinterpret_cast<const void*>(&LibraryIdentity)); !ownPath.empty()) {
                const auto directory = ownPath.parent_path();
                validatorModule_ = OpenLibrary(directory / kValidatorLibrary);
                module_ = OpenLibrary(directory / kCompilerLibrary);
            }
        }
        if (!module_) return;
		// dxcompiler loads the validator dynamically by basename. Applications such as
		// SKSE keep the compiler beside the plugin rather than beside the executable,
		// so explicitly preload the matching sibling validator before compiling.
		if (!validatorModule_) {
			if (const auto compilerPath = LibraryPath(module_); !compilerPath.empty())
				validatorModule_ = OpenLibrary(compilerPath.parent_path() / kValidatorLibrary);
		}
        const auto create = reinterpret_cast<DxcCreateInstanceProc>(LibrarySymbol(module_, "DxcCreateInstance"));
        if (!create || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils_))) ||
            FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler_)))) {
            compiler_.Reset(); utils_.Reset(); CloseLibrary(module_); module_ = nullptr;
        }
        compilerIdentity_ = LibraryIdentity(module_) + "|" + LibraryIdentity(validatorModule_);
    }
    ~Impl() {
		compiler_.Reset();
		utils_.Reset();
		CloseLibrary(module_);
		CloseLibrary(validatorModule_);
	}

    ShaderStoreHash VariantKey(const CompileArguments& arguments, ShaderBinaryFormat format) const noexcept {
        ShaderKeyBuilder key;
        key.Add(std::string_view("dxc")).Add(std::string_view(compilerIdentity_)).Add(static_cast<uint64_t>(format));
        AddList(key, arguments.shared);
        AddList(key, arguments.perVariant);
        AddList(key, arguments.extra);
        key.Add(std::wstring_view(arguments.rootName));
        // Without prefixes the key is what it always was.
        if (!arguments.includePrefixes.empty()) key.Add(kIncludePrefixesAreFacts);
        return key.Finish();
    }

    ShaderStoreHash CompileConfigKey(const CompileArguments& arguments, ShaderBinaryFormat format) const noexcept {
        ShaderKeyBuilder key;
        key.Add(std::string_view("dxc")).Add(std::string_view(compilerIdentity_)).Add(static_cast<uint64_t>(format));
        AddList(key, arguments.shared);
        AddList(key, arguments.extra);
        return key.Finish();
    }

    // The in-memory key. It also covers the source bytes and the generation, because a shader reload
    // can change either one for the same arguments, and the old result must not be returned then.
    uint64_t Key(const ShaderCompileRequest& request) const noexcept {
        BT_ZONE_SCOPE("ORG.ShaderCompiler.BuildKey");
        ShaderKeyBuilder key;
        const auto arguments = BuildArguments(request);
        key.Add(VariantKey(arguments, request.format)).Add(HashShaderBytes(request.source)).Add(store_->Generation());
        // Nothing checks a result in memory again, so the whole prefix table is in its key.
        if (!arguments.includePrefixKey.empty()) AddList(key, arguments.includePrefixKey);
        if (request.transform) key.Add(std::string_view("source-transform")).Add(std::string_view(request.transform->identity)).Add(std::string_view(request.transform->prologue));
        return key.Finish().low;
    }

    // Runs DXC. preprocess gives the -P text in output.text; otherwise the object in output.binary.
    struct Invocation {
        bool started{};  // False means DXC itself failed, not the shader.
        bool succeeded{};
        std::string text;
        std::vector<std::byte> binary;
        std::string diagnostics;
    };

    Invocation Invoke(const CompileArguments& arguments, const std::string* root, ShaderIncludeTracker& includes, bool preprocess) {
        Invocation invocation;
        const std::string_view source = root ? std::string_view(*root) : std::string_view{};
        ComPtr<IDxcBlobEncoding> sourceBlob;
        if (FAILED(utils_->CreateBlob(source.data(), static_cast<UINT32>(source.size()), DXC_CP_UTF8, &sourceBlob))) {
            invocation.diagnostics = "DXC failed to create the source blob";
            return invocation;
        }
        DxcBuffer buffer{ sourceBlob->GetBufferPointer(), sourceBlob->GetBufferSize(), DXC_CP_UTF8 };
        std::vector<const wchar_t*> raw;
        if (preprocess) raw.push_back(L"-P");
        for (const auto* list : { &arguments.shared, &arguments.perVariant, &arguments.extra })
            for (const auto& value : *list) raw.push_back(value.c_str());
        if (!arguments.rootName.empty()) raw.push_back(arguments.rootName.c_str());
        StoreIncludeHandler handler(*utils_.Get(), includes, arguments.includeBases, arguments.includePrefixes);
        ComPtr<IDxcResult> compileResult;
        if (FAILED(compiler_->Compile(&buffer, raw.data(), static_cast<UINT32>(raw.size()), &handler, IID_PPV_ARGS(&compileResult)))) {
            invocation.diagnostics = "DXC invocation failed";
            return invocation;
        }
        invocation.started = true;
        ComPtr<IDxcBlobUtf8> errors; compileResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
        if (errors && errors->GetStringLength()) invocation.diagnostics.assign(errors->GetStringPointer(), errors->GetStringLength());
        HRESULT status{}; compileResult->GetStatus(&status);
        if (FAILED(status)) return invocation;
        if (preprocess) {
            ComPtr<IDxcBlobUtf8> text; compileResult->GetOutput(DXC_OUT_HLSL, IID_PPV_ARGS(&text), nullptr);
            if (text) invocation.text.assign(text->GetStringPointer(), text->GetStringLength());
            invocation.succeeded = !invocation.text.empty();
            return invocation;
        }
        ComPtr<IDxcBlob> object; compileResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
        if (!object) { invocation.diagnostics += "\nDXC produced no object"; return invocation; }
        const auto* first = static_cast<const std::byte*>(object->GetBufferPointer());
        invocation.binary.assign(first, first + object->GetBufferSize());
        invocation.succeeded = true;
        return invocation;
    }

    // What the store runs when it cannot use a saved artifact.
    class Build final : public ShaderVariantBuild {
    public:
        Build(Impl& impl, const CompileArguments& arguments, ShaderBinaryFormat format) : impl_(impl), arguments_(arguments), format_(format) {}

        ShaderPreprocessOutput Preprocess(const std::string* root, ShaderIncludeTracker& includes) override {
            auto invocation = impl_.Invoke(arguments_, root, includes, true);
            ShaderPreprocessOutput output;
            output.succeeded = invocation.succeeded;
            // Nothing from DXC means something is wrong with DXC, and may not happen next time. An error message is about the shader.
            output.transientFailure = !invocation.succeeded && (!invocation.started || invocation.diagnostics.empty());
            output.text = std::move(invocation.text);
            output.diagnostics = std::move(invocation.diagnostics);
            return output;
        }

        ShaderCompileOutput Compile(const std::string* root, const ShaderPreprocessOutput&, ShaderIncludeTracker& includes) override {
            auto invocation = impl_.Invoke(arguments_, root, includes, false);
            ShaderCompileOutput output;
            output.succeeded = invocation.succeeded;
            output.transientFailure = !invocation.succeeded && (!invocation.started || invocation.diagnostics.empty());
            output.binary = std::move(invocation.binary);
            output.diagnostics = std::move(invocation.diagnostics);
            if (output.succeeded && format_ == ShaderBinaryFormat::Dxil && output.binary.size() >= 20 && std::memcmp(output.binary.data(), "DXBC", 4) == 0) {
                bool unsignedContainer = true;
                for (size_t index = 4; index < 20; ++index)
                    unsignedContainer &= output.binary[index] == std::byte{};
                if (unsignedContainer) {
                    // A missing DLL, not a problem with the shader: installing dxil.dll must not need the cache cleared.
                    output.succeeded = false;
                    output.transientFailure = true;
                    output.binary.clear();
                    output.diagnostics += "\nDXC produced unsigned DXIL; ensure the matching dxil.dll validator is available beside dxcompiler.dll";
                }
            }
            return output;
        }

    private:
        Impl& impl_;
        const CompileArguments& arguments_;
        ShaderBinaryFormat format_;
    };

    // What the store runs for a transform's kept text it cannot use: DXC's preprocess, then the host's rewrite.
    class TransformBuild final : public ShaderVariantBuild {
    public:
        TransformBuild(Impl& impl, const CompileArguments& arguments, const ShaderSourceTransform& transform) : impl_(impl), arguments_(arguments), transform_(transform) {}

        ShaderPreprocessOutput Preprocess(const std::string* root, ShaderIncludeTracker& includes) override {
            auto invocation = impl_.Invoke(arguments_, root, includes, true);
            ShaderPreprocessOutput output;
            output.succeeded = invocation.succeeded;
            output.transientFailure = !invocation.succeeded && (!invocation.started || invocation.diagnostics.empty());
            output.text = std::move(invocation.text);
            output.diagnostics = std::move(invocation.diagnostics);
            return output;
        }

        ShaderCompileOutput Compile(const std::string*, const ShaderPreprocessOutput& preprocessed, ShaderIncludeTracker&) override {
            ShaderCompileOutput output;
            if (!transform_.rewrite) { output.diagnostics = "the source transform has no rewrite"; return output; }
            auto rewritten = transform_.rewrite(preprocessed.text);
            output.diagnostics = std::move(rewritten.diagnostics);
            if (!rewritten.succeeded) return output;
            const auto* first = reinterpret_cast<const std::byte*>(rewritten.text.data());
            output.binary.assign(first, first + rewritten.text.size());
            output.succeeded = true;
            return output;
        }

    private:
        Impl& impl_;
        const CompileArguments& arguments_;
        const ShaderSourceTransform& transform_;
    };

    // The request's rewritten source, from the store or preprocessed and rewritten now. Its config is what the rewrite's
    // output depends on besides the preprocessed text; the variant adds the defines, include folders and root name.
    bool Transform(const ShaderCompileRequest& request, const CompileArguments& arguments, std::span<const std::byte> source, std::string& text, std::string& diagnostics) {
        const auto& transform = *request.transform;
        std::string root = transform.prologue;
        root.append(reinterpret_cast<const char*>(source.data()), source.size());
        ShaderKeyBuilder config;
        config.Add(std::string_view("source-transform")).Add(std::string_view(compilerIdentity_)).Add(std::string_view(transform.identity)).Add(static_cast<uint64_t>(request.format));
        AddList(config, arguments.shared);
        AddList(config, arguments.extra);
        const auto configKey = config.Finish();
        ShaderKeyBuilder variantKey;
        variantKey.Add(configKey);
        AddList(variantKey, arguments.perVariant);
        variantKey.Add(std::wstring_view(arguments.rootName));
        if (!arguments.includePrefixes.empty()) variantKey.Add(kIncludePrefixesAreFacts);
        TransformBuild build(*this, arguments, transform);
        ShaderVariantRequest variant;
        variant.variantKey = variantKey.Finish();
        variant.compileConfigKey = configKey;
        // Debug builds take their line numbers from the text, which the store's shared artifacts do not keep.
        variant.debug = request.debugInfo;
        variant.format = kTransformedSourceFormat;
        variant.fact = FactsOf(arguments);
        variant.rootPath = PathFromText(request.sourceName);
        variant.rootBytes = std::as_bytes(std::span(root.data(), root.size()));
        variant.hasRootBytes = true;
        variant.build = &build;
        auto resolved = store_->Resolve(variant);
        if (resolved.outcome == ShaderStoreOutcome::Failed) {
            diagnostics = resolved.diagnostics.empty() ? std::string("the source transform failed: no diagnostics") : std::move(resolved.diagnostics);
            return false;
        }
        text.assign(reinterpret_cast<const char*>(resolved.binary.data()), resolved.binary.size());
        return true;
    }

    ShaderArtifact CompileOwned(ShaderCompileRequest request, std::vector<std::byte> source, uint64_t key) {
        request.source = source;
        ShaderArtifact result{ key, request.format };
        { std::scoped_lock lock(mutex_); if (auto found = memory_.find(key); found != memory_.end()) { result = found->second; result.fromCache = true; result.warning.clear(); return result; } }
        if (!compiler_ || !utils_) { result.diagnostics = "dxcompiler.dll is unavailable"; return result; }
#if !defined(ORG_MODULE_SERVICES_HAS_SPIRV)
        if (request.format == ShaderBinaryFormat::Spirv) { result.diagnostics = "SPIR-V support was not compiled into ORGModuleServices"; return result; }
#endif
        const auto arguments = BuildArguments(request);
        // Includes and defines are resolved in the rewritten text, so the compile reads it alone. Its #line directives name the files.
        if (request.transform) {
            std::string transformed;
            if (!Transform(request, arguments, source, transformed, result.diagnostics)) return result;
            source.assign(reinterpret_cast<const std::byte*>(transformed.data()), reinterpret_cast<const std::byte*>(transformed.data()) + transformed.size());
            request.source = source;
            request.transform.reset();
        }
        Build build(*this, arguments, request.format);
        ShaderVariantRequest variant;
        variant.variantKey = VariantKey(arguments, request.format);
        variant.compileConfigKey = CompileConfigKey(arguments, request.format);
        variant.debug = request.debugInfo;
        variant.format = static_cast<uint8_t>(request.format);
        variant.fact = FactsOf(arguments);
        variant.rootPath = PathFromText(request.sourceName);
        variant.rootBytes = source;
        variant.hasRootBytes = true;
        variant.build = &build;
        auto resolved = store_->Resolve(variant);
        result.variantKey = variant.variantKey;
        result.diagnostics = std::move(resolved.diagnostics);
        if (resolved.outcome == ShaderStoreOutcome::Failed) return result;
        result.binary = std::move(resolved.binary);
        result.saved = std::move(resolved.saved);
        result.fromCache = resolved.outcome != ShaderStoreOutcome::Compiled;
        if (!result.fromCache && request.format == ShaderBinaryFormat::Dxil && request.target.starts_with(L"cs_")) {
            std::string entry;  // HLSL names are ASCII.
            for (const wchar_t c : request.entryPoint) entry += static_cast<char>(c);
            result.warning = ComputeLocalArrayWarning(result.binary, request.sourceName, entry);
        }
        if (inspector_ && !result.binary.empty()) inspector_(request, result);
        if (request.keepInMemory) { std::scoped_lock lock(mutex_); memory_[key] = result; }
        return result;
    }

    std::shared_ptr<ShaderStore> store_;
    std::string compilerIdentity_;
    ModuleHandle module_{};
	ModuleHandle validatorModule_{};
    ComPtr<IDxcUtils> utils_;
    ComPtr<IDxcCompiler3> compiler_;
    struct Flight : detail::CompletionFlight<ShaderArtifact> {
        // The compile, for the thread that sets taken. A queued flight can have two tasks, or a caller that runs it itself: the first
        // to take it runs it.
        ShaderCompileRequest request;
        std::vector<std::byte> source;
        std::atomic<bool> taken{ false };
        // Under mutex_: whether it is queued with the background submitter only.
        bool background{};
        // Under mutex_: whether a requester always needs the result, and the other requesters' flags.
        bool needed{};
        std::vector<std::shared_ptr<const std::atomic<bool>>> abandoned;

        void Join(const std::shared_ptr<const std::atomic<bool>>& flag) {
            if (flag) abandoned.push_back(flag);
            else needed = true;
        }
    };

    // Whether no requester needs the flight any more. It leaves the flight table with the decision, so a later request starts afresh.
    bool TakeAbandoned(const std::shared_ptr<Flight>& flight, uint64_t key) {
        std::scoped_lock lock(mutex_);
        if (flight->needed || !std::ranges::all_of(flight->abandoned, [](const auto& flag) { return flag->load(std::memory_order_acquire); })) return false;
        if (auto found = flights_.find(key); found != flights_.end() && found->second == flight) flights_.erase(found);
        return true;
    }

    // A compile task's body: on the submitter's thread, or the caller's (CompileHere). Nothing when another thread took the flight.
    void RunFlight(const std::shared_ptr<Flight>& flight, uint64_t key) {
        if (flight->taken.exchange(true, std::memory_order_acq_rel)) return;
        auto request = std::move(flight->request);
        auto source = std::move(flight->source);
        const auto format = request.format;
        if (TakeAbandoned(flight, key)) return FinishFlight(flight, key, ShaderArtifact{ key, format, {}, "the compile was abandoned before it ran" }, {});
        ShaderArtifact result;
        std::exception_ptr error;
        std::string message;
        try { result = CompileOwned(std::move(request), std::move(source), key); }
        catch (const std::exception& e) { error = std::current_exception(); message = e.what(); }
        catch (...) { error = std::current_exception(); message = "shader compilation failed"; }
        if (error) FinishFlight(flight, key, ShaderArtifact{ key, format, {}, std::move(message) }, error);
        else FinishFlight(flight, key, std::move(result), {});
    }
    // Leaves the flight table first, so a later request (also one a callback makes) finds the memory cache or starts
    // afresh, then completes the future and invokes the callbacks, outside mutex_.
    void FinishFlight(const std::shared_ptr<Flight>& flight, uint64_t key, ShaderArtifact result, std::exception_ptr error) {
        {
            std::scoped_lock lock(mutex_);
            if (auto found = flights_.find(key); found != flights_.end() && found->second == flight) flights_.erase(found);
        }
        if (error) flight->Fail(std::move(error), std::move(result));
        else flight->Complete(std::move(result));
    }

    std::mutex mutex_;
    std::unordered_map<uint64_t, ShaderArtifact> memory_;
    std::unordered_map<uint64_t, std::shared_ptr<Flight>> flights_;
    Submit submit_;
    Submit background_;
    Inspector inspector_;
};

namespace {

// Preprocess's include reader: files from disk, each read once and kept for the call.
class DiskIncludeTracker final : public ShaderIncludeTracker {
public:
    const std::string* Open(const std::filesystem::path& path) override {
        auto& file = files_[GenericPathText(path.lexically_normal())];
        if (!file) {
            std::ifstream stream(path, std::ios::binary);
            if (!stream) return nullptr;
            file = std::make_unique<std::string>((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        }
        return file.get();
    }

private:
    std::unordered_map<std::string, std::unique_ptr<std::string>> files_;
};

}

ShaderPreprocessOutput ShaderCompiler::Preprocess(const ShaderCompileRequest& request) {
    ShaderPreprocessOutput output;
    if (!impl_ || !impl_->compiler_ || !impl_->utils_) { output.diagnostics = "dxcompiler.dll is unavailable"; return output; }
    const auto arguments = BuildArguments(request);
    const std::string root(reinterpret_cast<const char*>(request.source.data()), request.source.size());
    DiskIncludeTracker includes;
    auto invocation = impl_->Invoke(arguments, &root, includes, true);
    output.succeeded = invocation.succeeded;
    output.transientFailure = !invocation.succeeded && (!invocation.started || invocation.diagnostics.empty());
    output.text = std::move(invocation.text);
    output.diagnostics = std::move(invocation.diagnostics);
    return output;
}

std::string ModuleBuildIdentity(const void* a_address) {
#if defined(_WIN32)
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module))
        return {};
    return LibraryIdentity(module);
#else
    const auto path = AddressPath(a_address);
    if (path.empty()) return {};
    std::ifstream stream(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return HashShaderText(bytes).ToHex();
#endif
}

ShaderCompiler::ShaderCompiler(std::filesystem::path cacheDirectory, std::filesystem::path compilerDirectory, std::shared_ptr<ShaderStore> store) :
    impl_(std::make_shared<Impl>(cacheDirectory, compilerDirectory, std::move(store))) {}
ShaderCompiler::~ShaderCompiler() = default;
ShaderCompiler::ShaderCompiler(ShaderCompiler&&) noexcept = default;
ShaderCompiler& ShaderCompiler::operator=(ShaderCompiler&&) noexcept = default;
bool ShaderCompiler::Available() const noexcept { return impl_ && impl_->compiler_; }
uint64_t ShaderCompiler::BuildKey(const ShaderCompileRequest& request) const noexcept { return impl_->Key(request); }
ShaderStore& ShaderCompiler::Store() const noexcept { return *impl_->store_; }

std::shared_future<ShaderArtifact> ShaderCompiler::CompileAsync(ShaderCompileRequest request) { return CompileAsync(std::move(request), {}); }

std::shared_future<ShaderArtifact> ShaderCompiler::CompileAsync(ShaderCompileRequest request, CompletionCallback onComplete) {
    return Start(std::move(request), std::move(onComplete), false);
}

std::shared_future<ShaderArtifact> ShaderCompiler::Start(ShaderCompileRequest request, CompletionCallback onComplete, bool onCaller) {
    BT_ZONE_SCOPE("ORG.ShaderCompiler.CompileAsync");
    const uint64_t key = BuildKey(request);
    BT_ZONE_NAMED(enqueueZone, "ORG.ShaderCompiler.Enqueue");
    std::optional<ShaderArtifact> hit;
    std::shared_ptr<Impl::Flight> flight;
    Submit submit;
    const auto format = request.format;
    bool owner = false;
    {
        std::scoped_lock lock(impl_->mutex_);
        if (auto found = impl_->memory_.find(key); found != impl_->memory_.end()) {
            hit = found->second; hit->fromCache = true;
        } else if (auto inFlight = impl_->flights_.find(key); inFlight != impl_->flights_.end()) {
            flight = inFlight->second;
            flight->Join(request.abandoned);
            // Queued behind a reload, but needed now: queued again, ahead.
            if (!request.background && std::exchange(flight->background, false)) submit = impl_->submit_;
        } else {
            flight = std::make_shared<Impl::Flight>();
            flight->Join(request.abandoned);
            flight->background = request.background && impl_->background_;
            submit = flight->background ? impl_->background_ : impl_->submit_;
            // The caller's source ends with this call.
            flight->source.assign(request.source.begin(), request.source.end());
            flight->request = std::move(request);
            flight->request.source = {};
            impl_->flights_.emplace(key, flight);
            owner = true;
        }
    }
    if (hit) {
        auto future = Impl::Flight::Ready(std::move(*hit));
        if (onComplete) onComplete(future.get());
        return future;
    }
    // The owner attaches before submitting, so its callback is queued; a joiner may find the flight already done and
    // is then invoked here, on its own thread.
    flight->Attach(std::move(onComplete));
    auto future = flight->Future();
    if (onCaller) {
        impl_->RunFlight(flight, key);
        return future;
    }
    if (!owner && !submit) return future;
    const bool accepted = detail::LaunchServiceTask(submit, [impl = impl_, flight, key] { impl->RunFlight(flight, key); });
    if (!accepted && owner && !flight->taken.exchange(true, std::memory_order_acq_rel))
        impl_->FinishFlight(flight, key, ShaderArtifact{ key, format, {}, "the shader compile submitter refused the request" }, {});
    return future;
}
void ShaderCompiler::Configure(Submit submit, Submit background) {
    std::scoped_lock lock(impl_->mutex_);
    impl_->submit_ = std::move(submit);
    impl_->background_ = std::move(background);
}
void ShaderCompiler::Inspect(Inspector inspector) { impl_->inspector_ = std::move(inspector); }
ShaderArtifact ShaderCompiler::Compile(ShaderCompileRequest request) { return CompileAsync(std::move(request)).get(); }
ShaderArtifact ShaderCompiler::CompileHere(ShaderCompileRequest request) { return Start(std::move(request), {}, true).get(); }
void ShaderCompiler::ClearMemoryCache() { std::scoped_lock lock(impl_->mutex_); impl_->memory_.clear(); }
}
