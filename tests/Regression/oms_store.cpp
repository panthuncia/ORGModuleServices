// Review 2026-12-26, area oms: the shader store. CPU only, real files in a temporary folder, a fake compiler.
// Usage: oms_store F1 | F6. Returns 0 pass, 1 the bug is present, 2 a broken control or setup, 77 skipped.

#include <ORGModuleServices/ShaderStore.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>

namespace {

namespace fs = std::filesystem;
using namespace org::services;

void WriteText(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

struct Folder {
    explicit Folder(const char* name) : path(fs::temp_directory_path() / name) {
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path / "Data");
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    ShaderStoreOptions Options(fs::path cache) const {
        ShaderStoreOptions options;
        options.sourceRoot = path / "Data";
        options.cacheDirectory = std::move(cache);
        options.saveInterval = std::chrono::milliseconds(0);
        return options;
    }
    fs::path path;
};

// Preprocesses to the include's text. Compiles the text it reads by opening the include again, as a compiler that runs on the
// original source with the store's include handler does (org::services::ShaderCompiler).
class ReopeningBuild final : public ShaderVariantBuild {
public:
    explicit ReopeningBuild(fs::path include) : include_(std::move(include)) {}

    ShaderPreprocessOutput Preprocess(const std::string*, ShaderIncludeTracker& includes) override {
        ShaderPreprocessOutput output;
        if (const auto* bytes = includes.Open(include_)) {
            output.text = *bytes;
            output.succeeded = true;
        }
        return output;
    }
    ShaderCompileOutput Compile(const std::string*, const ShaderPreprocessOutput&, ShaderIncludeTracker& includes) override {
        if (beforeCompile) beforeCompile();
        ShaderCompileOutput output;
        if (const auto* bytes = includes.Open(include_)) {
            const auto* first = reinterpret_cast<const std::byte*>(bytes->data());
            output.binary.assign(first, first + bytes->size());
            output.succeeded = true;
        }
        return output;
    }
    std::function<void()> beforeCompile;

private:
    fs::path include_;
};

std::string Resolve(ShaderStore& store, const Folder& folder, std::string_view variant, ShaderVariantBuild& build, ShaderStoreOutcome& outcome) {
    ShaderVariantRequest request;
    request.variantKey = HashShaderText(variant);
    request.compileConfigKey = HashShaderText("oms config");
    request.format = 1;
    request.rootPath = folder.path / "Data" / "Root.hlsl";
    request.build = &build;
    const auto result = store.Resolve(request);
    outcome = result.outcome;
    return std::string(reinterpret_cast<const char*>(result.binary.data()), result.binary.size());
}

// Expected values: ShaderIncludeTracker::Open says "The bytes stay valid for the whole build", and an artifact is keyed on its
// preprocessed text, so the artifact found for the text "first" must be the one compiled from "first".
int IncludeGenerations() {
    const Folder folder("org_regression_oms_f1");
    const auto include = folder.path / "Data" / "Common.hlsli";
    WriteText(folder.path / "Data" / "Root.hlsl", "root");
    ShaderStore store(folder.Options(folder.path / "Cache"));
    ShaderStoreOutcome outcome{};

    // Control: the file changes during the build, but no generation begins. The snapshot answers both opens alike.
    WriteText(include, "control");
    ReopeningBuild control(include);
    control.beforeCompile = [&] { WriteText(include, "control changed"); };
    const auto controlBinary = Resolve(store, folder, "control", control, outcome);
    if (outcome != ShaderStoreOutcome::Compiled || controlBinary != "control") {
        std::printf("CONTROL broken: outcome %d, binary '%s'\n", static_cast<int>(outcome), controlBinary.c_str());
        return 2;
    }
    std::printf("CONTROL ok\n");

    // The same with a hot reload (BeginGeneration) between the preprocess and the compile.
    WriteText(include, "first");
    store.BeginGeneration();
    ReopeningBuild reload(include);
    reload.beforeCompile = [&] {
        WriteText(include, "second");
        store.BeginGeneration();
    };
    const auto during = Resolve(store, folder, "variant", reload, outcome);
    if (outcome != ShaderStoreOutcome::Compiled) {
        std::printf("CONTROL broken: the build during the reload ended with outcome %d\n", static_cast<int>(outcome));
        return 2;
    }
    // The edit is undone. The variant's text is "first" again, so its artifact must be made from "first".
    WriteText(include, "first");
    store.BeginGeneration();
    ReopeningBuild plain(include);
    const auto after = Resolve(store, folder, "variant", plain, outcome);
    if (after != "first") {
        std::printf("BUG oms-F1: expected 'first' for the restored source, got '%s' (outcome %d; the build during the reload gave '%s')\n",
            after.c_str(), static_cast<int>(outcome), during.c_str());
        return 1;
    }
    std::printf("PASS oms-F1\n");
    return 0;
}

// Expected value: OwnsIndex is documented as false when another owner has this cache folder.
int FolderSpellings() {
#if defined(_WIN32)
    const Folder folder("org_regression_oms_f6");
    const auto cache = folder.path / "Cache";
    ShaderStore first(folder.Options(cache));
    ShaderStore same(folder.Options(cache));
    if (!first.OwnsIndex() || same.OwnsIndex()) {
        std::printf("CONTROL broken: first owns %d, a second store with the same spelling owns %d\n", first.OwnsIndex(), same.OwnsIndex());
        return 2;
    }
    std::printf("CONTROL ok\n");
    ShaderStore slash(folder.Options(cache / ""));
    if (slash.OwnsIndex()) {
        std::printf("BUG oms-F6: expected one owner of the folder, got a second one through the spelling with a trailing separator\n");
        return 1;
    }
    std::printf("PASS oms-F6\n");
    return 0;
#else
    std::printf("SKIPPED: the store takes no lock on this platform\n");
    return 77;
#endif
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view id = argc > 1 ? argv[1] : "";
    try {
        if (id == "F1") return IncludeGenerations();
        if (id == "F6") return FolderSpellings();
    } catch (const std::exception& e) {
        std::printf("SETUP broken: %s\n", e.what());
        return 2;
    }
    std::printf("usage: oms_store F1|F6\n");
    return 2;
}
