#include <ORGModuleServices/Modules/DefaultModulePipelineService.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include <ORGModuleServices/Modules/ModuleRootAbi.h>
#include <ORGModuleServices/Modules/ModuleRootLayout.h>
#include <ORGModuleServices/PathText.h>
#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>
#include <ORGModuleServices/ShaderCompiler.h>
#include <ORGModuleServices/ShaderSlots/ShaderSlots.h>

#include "Render/PipelineState.h"
#include "Resources/ResourceIdentifier.h"

namespace org::modules {

namespace {

namespace slots = org::services::slots;

// One stage of a declaration, with its target resolved.
struct Stage {
    rhi::ShaderStage stage{};
    PipelineShaderSource source;
};

// What the stages of one pipeline build into.
struct BuiltStages {
    std::vector<std::vector<std::byte>> binaries;  // in the order of the stages
    std::vector<std::string> mandatory;
    std::vector<std::string> optional;
    uint64_t sourceHash = 0;
    uint64_t bytecodeHash = 0;
};

std::wstring DefaultTarget(rhi::ShaderStage stage) {
    switch (stage) {
    case rhi::ShaderStage::Compute: return L"cs_6_6";
    case rhi::ShaderStage::Vertex: return L"vs_6_6";
    case rhi::ShaderStage::Pixel: return L"ps_6_6";
    case rhi::ShaderStage::Mesh: return L"ms_6_6";
    case rhi::ShaderStage::Task: return L"as_6_6";
    default: return {};
    }
}

Stage MakeStage(rhi::ShaderStage kind, const PipelineShaderSource& source) {
    Stage stage{ kind, source };
    if (stage.source.target.empty()) stage.source.target = DefaultTarget(kind);
    return stage;
}

// Entry points and names are ASCII identifiers.
std::string Narrow(std::wstring_view text) {
    std::string out;
    out.reserve(text.size());
    for (const wchar_t c : text) out.push_back(static_cast<char>(c));
    return out;
}

uint64_t Fnv(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}
constexpr uint64_t kFnvBasis = 1469598103934665603ull;

void AppendKey(std::wstring& key, std::wstring_view part) {
    key.append(part);
    key.push_back(L'\x1F');
}

std::wstring StagesKey(wchar_t kind, const std::vector<Stage>& stages, const std::vector<PipelineShaderDefine>& defines, const std::string& name) {
    std::wstring key(1, kind);
    key.push_back(L'\x1E');
    for (const auto& stage : stages) {
        AppendKey(key, std::to_wstring(static_cast<uint32_t>(stage.stage)));
        AppendKey(key, stage.source.path);
        AppendKey(key, stage.source.entry);
        AppendKey(key, stage.source.target);
    }
    key.push_back(L'\x1E');
    for (const auto& define : defines) {
        AppendKey(key, define.name);
        AppendKey(key, define.value);
    }
    key.push_back(L'\x1E');
    AppendKey(key, std::wstring(name.begin(), name.end()));
    return key;
}

std::string NormalizedPrefix(std::string prefix) {
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');
    return prefix;
}

bool SameDirectory(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code error;
    if (std::filesystem::equivalent(a, b, error)) return true;
    return a.lexically_normal() == b.lexically_normal();
}

// The file's bytes without a UTF-8 byte order mark; nullopt when it cannot be read.
std::optional<std::string> ReadText(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (text.size() >= 3 && std::memcmp(text.data(), "\xEF\xBB\xBF", 3) == 0) text.erase(0, 3);
    return text;
}

std::span<const std::byte> Bytes(const std::string& text) {
    return { reinterpret_cast<const std::byte*>(text.data()), text.size() };
}

class BuiltPipelineSource final : public IPipelineSource {
public:
    explicit BuiltPipelineSource(std::shared_ptr<const org::PipelineStatePayload> payload) : m_payload(std::move(payload)) {}
    std::shared_ptr<const org::PipelineStatePayload> Bound() const override { return m_payload; }
    const org::PipelineStatePayload* Peek() const noexcept override { return m_payload.get(); }

private:
    std::shared_ptr<const org::PipelineStatePayload> m_payload;
};

class BuiltCommandSignatureSource final : public ICommandSignatureSource {
public:
    explicit BuiltCommandSignatureSource(std::shared_ptr<const rhi::CommandSignaturePtr> signature) : m_signature(std::move(signature)) {}
    std::shared_ptr<const rhi::CommandSignaturePtr> Primary() const override { return m_signature; }

private:
    std::shared_ptr<const rhi::CommandSignaturePtr> m_signature;
};

} // namespace

struct DefaultModulePipelineService::State {
    DefaultModulePipelineServiceDesc desc;
    mutable std::mutex mutex;
    std::shared_ptr<rhi::PipelineLayoutPtr> layouts[2];  // by abi::ModuleLayoutKind, made on first use
    std::map<std::wstring, std::shared_ptr<const BuiltPipelineSource>> pipelines;  // null: the build failed
    std::map<std::string, std::shared_ptr<const BuiltCommandSignatureSource>> signatures;
    size_t failed = 0;

    void Log(std::string_view message) const {
        if (desc.log) desc.log(message);
        else std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data());
    }

    // The ABI layout of a kind, or null when the device refused it.
    std::shared_ptr<rhi::PipelineLayoutPtr> Layout(abi::ModuleLayoutKind kind) {
        auto& layout = layouts[kind == abi::ModuleLayoutKind::Graphics ? 1 : 0];
        if (layout) return layout;
        auto created = std::make_shared<rhi::PipelineLayoutPtr>();
        if (rhi::Failed(abi::CreateModulePipelineLayout(desc.device, kind, *created)) || !*created) {
            Log("DefaultModulePipelineService: the device refused the module ABI layout");
            return {};
        }
        (*created)->SetName(kind == abi::ModuleLayoutKind::Graphics ? "Module ABI v1 graphics layout" : "Module ABI v1 compute layout");
        layout = std::move(created);
        return layout;
    }

    // Preprocesses every stage, joins their slot names, rewrites and compiles each one. Nullopt, with error set, on failure.
    std::optional<BuiltStages> Build(const std::vector<Stage>& stages, const std::vector<PipelineShaderDefine>& defines, std::string& error) {
        auto* compiler = desc.compiler;
        if (!compiler || !compiler->Available()) {
            error = "no shader compiler";
            return std::nullopt;
        }
        const auto prefixes = org::services::ShaderIncludePrefixes();
        const slots::ScanOptions options{ desc.leftoverPrefixes };

        struct Prepared {
            std::filesystem::path path;
            std::string root;
            org::services::ShaderCompileRequest request;
            std::string preprocessed;
            slots::PreparedShaderSource scan;
        };
        std::vector<Prepared> prepared(stages.size());
        std::set<std::string> mandatory;
        std::set<std::string> optional;
        for (size_t index = 0; index < stages.size(); ++index) {
            const Stage& stage = stages[index];
            Prepared& out = prepared[index];
            const std::filesystem::path relative(stage.source.path);
            const auto resolved = org::services::ResolveShaderIncludePrefix(relative, prefixes);
            out.path = resolved ? *resolved : desc.shaderRoot / relative;
            auto text = ReadText(out.path);
            if (!text) {
                error = "missing shader source " + PathText(out.path);
                return std::nullopt;
            }
            out.root = std::move(*text);
            auto& request = out.request;
            request.sourceName = GenericPathText(out.path);
            request.source = Bytes(out.root);
            request.entryPoint = stage.source.entry;
            request.target = stage.source.target;
            for (const auto& define : desc.defines) request.defines.push_back({ define.name, define.value });
            for (const auto& define : defines) request.defines.push_back({ define.name, define.value });
            request.includeDirectories = { desc.shaderRoot };
            request.includePrefixes = prefixes;
            request.format = org::services::ShaderBinaryFormat::Dxil;
            request.warningsAsErrors = desc.warningsAsErrors;
            request.debugInfo = desc.debugInfo;
            request.keepInMemory = false;
            auto preprocessed = compiler->Preprocess(request);
            if (!preprocessed.succeeded) {
                error = "preprocessing " + PathText(out.path) + " (" + Narrow(stage.source.entry) + ") failed:\n" + preprocessed.diagnostics;
                return std::nullopt;
            }
            out.preprocessed = std::move(preprocessed.text);
            try {
                out.scan = slots::PrepareShaderSourceForEntryPoint(out.preprocessed, Narrow(stage.source.entry));
            } catch (const std::exception& failure) {
                error = "scanning " + PathText(out.path) + " failed: " + failure.what();
                return std::nullopt;
            }
            mandatory.insert(out.scan.mandatoryIDs.begin(), out.scan.mandatoryIDs.end());
            optional.insert(out.scan.optionalIDs.begin(), out.scan.optionalIDs.end());
        }
        // A name some stage needs is mandatory for the pipeline: one slot, not two.
        for (const auto& name : mandatory) optional.erase(name);

        BuiltStages built;
        built.mandatory.assign(mandatory.begin(), mandatory.end());
        built.optional.assign(optional.begin(), optional.end());
        if (built.mandatory.size() + built.optional.size() > abi::NumResourceDescriptorIndicesRootConstants) {
            error = "the stages name " + std::to_string(built.mandatory.size() + built.optional.size()) + " descriptor slots; the ABI has " +
                std::to_string(abi::NumResourceDescriptorIndicesRootConstants);
            return std::nullopt;
        }
        const auto replacements = slots::BuildReplacementMap(built.mandatory, built.optional, options);

        built.sourceHash = kFnvBasis;
        built.bytecodeHash = kFnvBasis;
        for (size_t index = 0; index < stages.size(); ++index) {
            Prepared& stage = prepared[index];
            std::string finalSource;
            try {
                finalSource = slots::FinalizePreparedShaderSource(stage.scan, replacements, options);
            } catch (const std::exception& failure) {
                error = "rewriting " + PathText(stage.path) + " failed: " + failure.what();
                return std::nullopt;
            }
            if (stage.scan.diagnostics.usedFallbackRewrite)
                Log("DefaultModulePipelineService: slot scan fallback for " + PathText(stage.path) + ": " +
                    slots::FormatShaderPreprocessDiagnostics(stage.scan.diagnostics));
            if (finalSource.empty()) finalSource = stage.preprocessed;
            built.sourceHash = Fnv(built.sourceHash, finalSource.data(), finalSource.size());

            // The rewritten text is complete: no includes, no defines.
            auto request = stage.request;
            request.source = Bytes(finalSource);
            request.defines.clear();
            request.includeDirectories.clear();
            request.includePrefixes.clear();
            const auto artifact = compiler->CompileHere(std::move(request));
            if (!artifact) {
                error = "compiling " + PathText(stage.path) + " (" + Narrow(stages[index].source.entry) + ") failed:\n" + artifact.diagnostics;
                return std::nullopt;
            }
            built.bytecodeHash = Fnv(built.bytecodeHash, artifact.binary.data(), artifact.binary.size());
            built.binaries.push_back(artifact.binary);
        }
        return built;
    }

    // The payload: the pipeline on the layout, its slots in the order the rewrite numbered them.
    std::shared_ptr<const org::PipelineStatePayload> MakePayload(const std::vector<Stage>& stages, const BuiltStages& built,
        const std::shared_ptr<rhi::PipelineLayoutPtr>& layout, const GraphicsPipelineDesc* graphics, const std::string& name, std::string& error) {
        const rhi::SubobjLayout layoutItem{ (*layout)->GetHandle() };
        std::vector<rhi::SubobjShader> shaders;
        shaders.reserve(stages.size());
        std::vector<rhi::PipelineStreamItem> items;
        items.push_back(rhi::Make(layoutItem));
        for (size_t index = 0; index < stages.size(); ++index) {
            const auto& binary = built.binaries[index];
            shaders.push_back({ stages[index].stage, { binary.data(), static_cast<uint32_t>(binary.size()) }, Narrow(stages[index].source.entry) });
            items.push_back(rhi::Make(shaders.back()));
        }
        rhi::SubobjRaster raster;
        rhi::SubobjBlend blend;
        rhi::SubobjDepth depth;
        rhi::SubobjRTVs targets;
        rhi::SubobjDSV depthFormat;
        rhi::SubobjSample sample;
        rhi::SubobjPrimitiveTopology topology;
        if (graphics) {
            if (graphics->raster) { raster.rs = *graphics->raster; items.push_back(rhi::Make(raster)); }
            if (graphics->blend) { blend.bs = *graphics->blend; items.push_back(rhi::Make(blend)); }
            if (graphics->depth) { depth.ds = *graphics->depth; items.push_back(rhi::Make(depth)); }
            if (graphics->renderTargets) { targets.rt = *graphics->renderTargets; items.push_back(rhi::Make(targets)); }
            if (graphics->depthFormat) { depthFormat.dsv = *graphics->depthFormat; items.push_back(rhi::Make(depthFormat)); }
            if (graphics->sample) { sample.sd = *graphics->sample; items.push_back(rhi::Make(sample)); }
            if (graphics->topology || !graphics->mesh) {
                topology.pt = graphics->topology.value_or(rhi::PrimitiveTopology::TriangleList);
                items.push_back(rhi::Make(topology));
            }
        }
        rhi::PipelinePtr pipeline;
        auto device = desc.device;
        if (rhi::Failed(device.CreatePipeline(items.data(), static_cast<uint32_t>(items.size()), pipeline)) || !pipeline) {
            error = "the device refused the pipeline";
            return {};
        }
        if (!name.empty()) pipeline->SetName(name.c_str());

        org::PipelineResources resources;
        for (const auto& slot : built.mandatory) resources.mandatoryResourceDescriptorSlots.emplace_back(slot);
        for (const auto& slot : built.optional) resources.optionalResourceDescriptorSlots.emplace_back(slot);
        std::vector<std::string> all = built.mandatory;
        all.insert(all.end(), built.optional.begin(), built.optional.end());
        auto payload = std::make_shared<org::PipelineStatePayload>(std::move(pipeline), slots::HashSlotList(all), std::move(resources), 1,
            built.sourceHash, built.bytecodeHash, name);
        payload->layoutOwner = layout;
        payload->layout = (*layout)->GetHandle();
        return payload;
    }

    ModulePipeline Declare(wchar_t kindKey, abi::ModuleLayoutKind kind, const std::vector<Stage>& stages,
        const std::vector<PipelineShaderDefine>& defines, const std::string& name, const GraphicsPipelineDesc* graphics) {
        const std::wstring key = StagesKey(kindKey, stages, defines, name);
        std::scoped_lock lock(mutex);
        if (const auto found = pipelines.find(key); found != pipelines.end())
            return found->second ? ModulePipeline(found->second) : ModulePipeline{};
        std::string error;
        std::shared_ptr<const BuiltPipelineSource> source;
        if (stages.empty()) {
            error = "no stages";
        } else if (const auto layout = Layout(kind)) {
            if (const auto built = Build(stages, defines, error)) {
                if (auto payload = MakePayload(stages, *built, layout, graphics, name, error))
                    source = std::make_shared<const BuiltPipelineSource>(std::move(payload));
            }
        } else {
            error = "no layout";
        }
        pipelines.emplace(key, source);
        if (!source) {
            ++failed;
            Log("DefaultModulePipelineService: pipeline '" + name + "' could not be built: " + error);
            return {};
        }
        return ModulePipeline(source);
    }
};

DefaultModulePipelineService::DefaultModulePipelineService(DefaultModulePipelineServiceDesc desc) : m_state(std::make_shared<State>()) {
    m_state->desc = std::move(desc);
}

DefaultModulePipelineService::~DefaultModulePipelineService() = default;

bool DefaultModulePipelineService::RegisterShaderRoot(const ShaderRootDesc& root) {
    const std::string prefix = NormalizedPrefix(root.virtualPrefix);
    if (prefix.empty() || prefix == "/" || root.directory.empty()) return false;
    std::scoped_lock lock(m_state->mutex);
    for (const auto& existing : org::services::ShaderIncludePrefixes()) {
        if (existing.prefix != prefix) continue;
        if (SameDirectory(existing.directory, root.directory)) return true;
        m_state->Log("DefaultModulePipelineService: shader root '" + prefix + "' refused: it is registered for " + PathText(existing.directory) +
            ", not " + PathText(root.directory));
        return false;
    }
    // The scan accepts any slot name, so the root's slot prefixes need no registration.
    org::services::RegisterShaderIncludePrefix(prefix, root.directory);
    return true;
}

ModulePipeline DefaultModulePipelineService::DeclarePipeline(const ComputePipelineDesc& desc) {
    const std::vector<Stage> stages{ MakeStage(rhi::ShaderStage::Compute, desc.shader) };
    return m_state->Declare(L'C', abi::ModuleLayoutKind::Compute, stages, desc.defines, desc.name, nullptr);
}

ModulePipeline DefaultModulePipelineService::DeclarePipeline(const GraphicsPipelineDesc& desc) {
    std::vector<Stage> stages;
    if (desc.vertex) stages.push_back(MakeStage(rhi::ShaderStage::Vertex, *desc.vertex));
    if (desc.amplification) stages.push_back(MakeStage(rhi::ShaderStage::Task, *desc.amplification));
    if (desc.mesh) stages.push_back(MakeStage(rhi::ShaderStage::Mesh, *desc.mesh));
    if (desc.pixel) stages.push_back(MakeStage(rhi::ShaderStage::Pixel, *desc.pixel));
    return m_state->Declare(L'G', abi::ModuleLayoutKind::Graphics, stages, desc.defines, desc.name, &desc);
}

ModuleCommandSignature DefaultModulePipelineService::DeclareCommandSignature(const CommandSignatureDesc& desc) {
    std::string key = desc.name;
    key.push_back('\x1F');
    key += std::to_string(static_cast<uint32_t>(desc.layout)) + "|" + std::to_string(desc.byteStride) + "|" +
        std::to_string(desc.unorderedSequences) + std::to_string(desc.explicitPreprocess);
    for (const auto& arg : desc.args) {
        key.push_back('\x1F');
        key += std::to_string(static_cast<uint32_t>(arg.kind));
        char bytes[sizeof(arg.u)];
        std::memcpy(bytes, &arg.u, sizeof(arg.u));
        key.append(bytes, sizeof(bytes));
    }
    std::scoped_lock lock(m_state->mutex);
    if (const auto found = m_state->signatures.find(key); found != m_state->signatures.end())
        return found->second ? ModuleCommandSignature(found->second) : ModuleCommandSignature{};
    std::shared_ptr<const BuiltCommandSignatureSource> source;
    if (const auto layout = m_state->Layout(desc.layout)) {
        rhi::CommandSignatureDesc out{};
        out.args = rhi::Span<rhi::IndirectArg>(desc.args.data(), static_cast<uint32_t>(desc.args.size()));
        out.byteStride = desc.byteStride;
        out.unorderedSequences = desc.unorderedSequences;
        out.explicitPreprocess = desc.explicitPreprocess;
        auto signature = std::make_shared<rhi::CommandSignaturePtr>();
        auto device = m_state->desc.device;
        if (!rhi::Failed(device.CreateCommandSignature(out, (*layout)->GetHandle(), *signature)) && *signature) {
            // The signature names the layout: keep the layout alive with it.
            std::shared_ptr<const rhi::CommandSignaturePtr> held(signature.get(), [signature, layout](const rhi::CommandSignaturePtr*) {});
            source = std::make_shared<const BuiltCommandSignatureSource>(std::move(held));
        }
    }
    m_state->signatures.emplace(key, source);
    if (!source) {
        m_state->Log("DefaultModulePipelineService: command signature '" + desc.name + "' could not be created");
        return {};
    }
    return ModuleCommandSignature(source);
}

size_t DefaultModulePipelineService::FailedPipelineCount() const {
    std::scoped_lock lock(m_state->mutex);
    return m_state->failed;
}

} // namespace org::modules
