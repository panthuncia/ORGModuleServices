// Tests for ShaderStore, using real files and a fake compiler that counts its calls.
//
// The fake preprocessor understands just enough:
//  - `#include "x"` tries each search directory in order, and inserts the file.
//  - `//` comments are removed.
//  - Each include writes a `#line` marker, as a real preprocessor does.
//  - `#error` fails preprocessing, and a line `compile_error` fails the compile.
// The fake compiler's output is the text it was given plus the build's flags, so a stale result is visible.

#include <ORGModuleServices/ShaderStore.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace org::services;

#define CHECK(condition)                                                                 \
    do {                                                                                 \
        if (!(condition)) {                                                              \
            std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

std::atomic<int> g_preprocesses{};
std::atomic<int> g_compiles{};

void ResetCounts() { g_preprocesses = 0; g_compiles = 0; }

void WriteFile(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::string ReadFile(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::stringstream text;
    text << stream.rdbuf();
    return text.str();
}

class FakeBuild final : public ShaderVariantBuild {
public:
    FakeBuild(std::vector<fs::path> searchDirectories, std::string defines) :
        search_(std::move(searchDirectories)), defines_(std::move(defines)) {}

    ShaderPreprocessOutput Preprocess(const std::string* root, ShaderIncludeTracker& includes) override {
        ++g_preprocesses;
        ShaderPreprocessOutput output;
        if (!root) { output.diagnostics = "no root"; return output; }
        for (const auto& [name, value] : facts) includes.NoteFact(name, value);
        output.succeeded = Expand(*root, includes, output);
        return output;
    }

    ShaderCompileOutput Compile(const std::string*, const ShaderPreprocessOutput& preprocessed, ShaderIncludeTracker&) override {
        ++g_compiles;
        ShaderCompileOutput output;
        if (preprocessed.text.find("compile_error") != std::string::npos) { output.diagnostics = "compile error"; return output; }
        if (transient) { output.transientFailure = true; output.diagnostics = "out of memory"; return output; }
        const auto text = "compiled(" + flags + "): " + preprocessed.text;
        const auto* first = reinterpret_cast<const std::byte*>(text.data());
        output.binary.assign(first, first + text.size());
        output.succeeded = true;
        return output;
    }

    std::string flags;
    bool transient{};
    std::vector<std::pair<std::string, std::string>> facts;

private:
    bool Expand(const std::string& source, ShaderIncludeTracker& includes, ShaderPreprocessOutput& output) {
        std::istringstream lines(source);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.starts_with("#include \"")) {
                const auto name = line.substr(10, line.size() - 11);
                const std::string* found = nullptr;
                for (const auto& directory : search_)
                    if ((found = includes.Open(directory / name))) break;
                if (!found) { output.diagnostics = "cannot open " + name; return false; }
                output.text += "#line 1 \"" + name + "\"\n";
                if (!Expand(*found, includes, output)) return false;
                continue;
            }
            if (line.starts_with("#error")) { output.diagnostics = line; return false; }
            if (const auto comment = line.find("//"); comment != std::string::npos) line.resize(comment);
            output.text += line + "\n";
        }
        // A define only reaches the text when the source asks for it, as with macro expansion.
        if (source.find("USE_DEFINES") != std::string::npos) output.text += defines_ + "\n";
        return true;
    }

    std::vector<fs::path> search_;
    std::string defines_;
};

// A temporary game folder: Data/Shaders plus a cache folder.
struct Fixture {
    Fixture() {
        static std::atomic<int> counter{};
        folder = fs::temp_directory_path() / ("org_shader_store_test_" + std::to_string(++counter));
        fs::remove_all(folder);
        fs::create_directories(shaders());
        ResetCounts();
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(folder, ec);
    }
    fs::path shaders() const { return folder / "Data" / "Shaders"; }
    fs::path cache() const { return folder / "Cache"; }

    ShaderStoreOptions Options() const {
        ShaderStoreOptions options;
        options.sourceRoot = folder / "Data";
        options.cacheDirectory = cache();
        options.saveInterval = std::chrono::milliseconds(0);
        return options;
    }
    fs::path folder;
};

struct Variant {
    std::string rootName{ "Root.hlsl" };
    std::string defines;
    std::string flags;
    bool debug{};
    uint8_t format{ 1 };
};

ShaderStoreHash ConfigKeyOf(const Variant& variant) {
    ShaderKeyBuilder config;
    config.Add(std::string_view("fake")).Add(std::string_view(variant.flags));
    return config.Finish();
}

ShaderStoreHash VariantKeyOf(const Variant& variant) {
    ShaderKeyBuilder key;
    key.Add(ConfigKeyOf(variant)).Add(std::string_view(variant.rootName)).Add(std::string_view(variant.defines)).Add(static_cast<uint64_t>(variant.debug));
    return key.Finish();
}

ShaderStoreResult Run(ShaderStore& store, const Fixture& fixture, const Variant& variant = {}, std::vector<fs::path> search = {}, const std::string* generatedRoot = nullptr, bool transient = false) {
    if (search.empty()) search.push_back(fixture.shaders());
    FakeBuild build(std::move(search), variant.defines);
    build.flags = variant.flags;
    build.transient = transient;
    ShaderVariantRequest request;
    request.compileConfigKey = ConfigKeyOf(variant);
    request.variantKey = VariantKeyOf(variant);
    request.debug = variant.debug;
    request.format = variant.format;
    request.rootPath = fixture.shaders() / variant.rootName;
    if (generatedRoot) {
        request.rootBytes = std::as_bytes(std::span(*generatedRoot));
        request.hasRootBytes = true;
    }
    request.build = &build;
    return store.Resolve(request);
}

std::string Text(const ShaderStoreResult& result) { return std::string(reinterpret_cast<const char*>(result.binary.data()), result.binary.size()); }

// Text that zstd cannot shrink much, so sizes on disk stay close to the text's size.
std::string Noise(size_t size, uint32_t seed) {
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.";
    std::string text(size, ' ');
    for (auto& c : text) {
        seed = seed * 1664525u + 1013904223u;
        c = kAlphabet[(seed >> 24) & 63];
    }
    return text + "\n";
}

// The store's pack files, in id order.
std::vector<fs::path> PackFiles(const fs::path& cache) {
    std::vector<fs::path> packs;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(cache / "packs", ec))
        if (entry.path().extension() == ".pack") packs.push_back(entry.path());
    std::sort(packs.begin(), packs.end());
    return packs;
}

uint64_t PackBytes(const fs::path& cache) {
    uint64_t total = 0;
    for (const auto& pack : PackFiles(cache)) total += fs::file_size(pack);
    return total;
}

// Both index slots as they are now, to put back later as if no later save had happened.
struct IndexCopy {
    explicit IndexCopy(const fs::path& cache) : cache_(cache) {
        for (int i = 0; i < 2; ++i) {
            const auto path = cache_ / kSlots[i];
            if (fs::exists(path)) slots_[i] = ReadFile(path);
        }
    }
    void Restore() const {
        for (int i = 0; i < 2; ++i) {
            const auto path = cache_ / kSlots[i];
            std::error_code ec;
            if (slots_[i]) WriteFile(path, *slots_[i]);
            else fs::remove(path, ec);
        }
    }

private:
    static constexpr const char* kSlots[2] = { "index.a", "index.b" };
    fs::path cache_;
    std::optional<std::string> slots_[2];
};

// One "boot": a fresh store over the same folder, as a new game process would make.
template <typename Body> void Boot(ShaderStoreOptions options, Body&& body) {
    ResetCounts();
    ShaderStore store(std::move(options));
    body(store);
}
template <typename Body> void Boot(const Fixture& fixture, Body&& body) { Boot(fixture.Options(), std::forward<Body>(body)); }

void WriteBasicShaders(const Fixture& fixture) {
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Common.hlsli\"\nmain code\n");
    WriteFile(fixture.shaders() / "Common.hlsli", "common code\n");
}

void TestSecondBootDoesNoWork() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    std::string first;
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(result.miss == ShaderStoreMiss::NoRecord);
        first = Text(result);
        CHECK(g_compiles == 1);
        CHECK(g_preprocesses == 1);
    });
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Hit);
        CHECK(Text(result) == first);
        CHECK(g_compiles == 0);
        CHECK(g_preprocesses == 0);
        CHECK(store.Stats().hits == 1);
    });
}

void TestTouchedAndFutureTimesDoNoWork() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    // Far in the future, then far in the past: file times must not matter at all.
    for (const auto offset : { std::chrono::hours(24 * 365), std::chrono::hours(-24 * 365 * 5) }) {
        for (const auto& entry : fs::directory_iterator(fixture.shaders()))
            fs::last_write_time(entry.path(), fs::file_time_type::clock::now() + offset);
        Boot(fixture, [&](ShaderStore& store) {
            CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
            CHECK(g_compiles == 0);
            CHECK(g_preprocesses == 0);
        });
    }
}

void TestLosingTheIndexNeverCompiles() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    std::error_code ec;
    fs::remove(fixture.cache() / "index.a", ec);
    fs::remove(fixture.cache() / "index.b", ec);
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(g_preprocesses == 1);
        CHECK(g_compiles == 0);
    });
    // The index was rebuilt, so the next boot does nothing.
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
    });
}

void TestCommentEditIsAbsorbedAndRevertCompilesNothing() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    WriteFile(fixture.shaders() / "Common.hlsli", "// a comment\n\n\ncommon code\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Absorbed);
        CHECK(result.miss == ShaderStoreMiss::DependencyChanged);
        CHECK(result.changedFile == "shaders/common.hlsli");
        CHECK(g_preprocesses == 1);
        CHECK(g_compiles == 0);
    });
    // A real edit compiles, and the output really changes.
    WriteFile(fixture.shaders() / "Common.hlsli", "new code\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("new code") != std::string::npos);
        CHECK(g_compiles == 1);
    });
    // Reverting finds the old artifact.
    WriteFile(fixture.shaders() / "Common.hlsli", "common code\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Absorbed);
        CHECK(Text(result).find("common code") != std::string::npos);
        CHECK(g_compiles == 0);
    });
}

void TestChangesThatTimestampsMissAreDetected() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    const auto path = fixture.shaders() / "Common.hlsli";
    const auto time = fs::last_write_time(path);
    // Same size and same time, different content. Only a content hash can see this.
    WriteFile(path, "COMMON CODE\n");
    fs::last_write_time(path, time);
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("COMMON CODE") != std::string::npos);
    });
    // A file older than the cache, as a mod install gives: also detected.
    WriteFile(path, "older mod\n");
    fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::hours(24 * 365 * 3));
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("older mod") != std::string::npos);
    });
}

void TestOnlyDependentVariantsRebuild() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "A.hlsl", "#include \"OnlyA.hlsli\"\na\n");
    WriteFile(fixture.shaders() / "B.hlsl", "b\n");
    WriteFile(fixture.shaders() / "OnlyA.hlsli", "only a\n");
    const Variant a{ "A.hlsl" }, b{ "B.hlsl" };
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture, a); Run(store, fixture, b); CHECK(g_compiles == 2); });
    WriteFile(fixture.shaders() / "OnlyA.hlsli", "changed\n");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, b).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
        CHECK(Run(store, fixture, a).outcome == ShaderStoreOutcome::Compiled);
        CHECK(g_compiles == 1);
    });
}

void TestFilesNeverOpenedDoNotCount() {
    // A file this variant never opened cannot invalidate it. A regex scan of the tree would count it.
    Fixture fixture;
    WriteBasicShaders(fixture);
    WriteFile(fixture.shaders() / "Unrelated.hlsli", "unrelated\n");
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    WriteFile(fixture.shaders() / "Unrelated.hlsli", "edited\n");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
    });
}

void TestNewFileShadowingAnIncludeIsDetected() {
    Fixture fixture;
    const auto first = fixture.shaders() / "First";
    const auto second = fixture.shaders() / "Second";
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"X.hlsli\"\n");
    WriteFile(second / "X.hlsli", "from second\n");
    const std::vector<fs::path> search{ first, second };
    Boot(fixture, [&](ShaderStore& store) { CHECK(Text(Run(store, fixture, {}, search)).find("from second") != std::string::npos); });
    // No recorded file changed. Only the recorded absence shows that this matters.
    WriteFile(first / "X.hlsli", "from first\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture, {}, search);
        CHECK(result.miss == ShaderStoreMiss::DependencyChanged);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("from first") != std::string::npos);
    });
    // Removing it again goes back without compiling.
    fs::remove(first / "X.hlsli");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Text(Run(store, fixture, {}, search)).find("from second") != std::string::npos);
        CHECK(g_compiles == 0);
    });
}

void TestFlagsSeparateVariants() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    const Variant base, flagged{ "Root.hlsl", "", "partial_precision" };
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture, base); });
    // V1 reused the old file here: its path does not contain the flags.
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture, flagged);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("partial_precision") != std::string::npos);
    });
    // Toggling back needs nothing, and neither does toggling forward again.
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, base).outcome == ShaderStoreOutcome::Hit);
        CHECK(Run(store, fixture, flagged).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
    });
}

void TestVariantsWithTheSameTextShareOneArtifact() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    // This shader never looks at the define, so both variants compile to the same thing.
    const Variant one{ "Root.hlsl", "UNUSED_A" }, two{ "Root.hlsl", "UNUSED_B" };
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, one).outcome == ShaderStoreOutcome::Compiled);
        CHECK(Run(store, fixture, two).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(g_compiles == 1);
    });
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, two).outcome == ShaderStoreOutcome::Hit);
        CHECK(Run(store, fixture, one).outcome == ShaderStoreOutcome::Hit);
    });
}

void TestDefinesThatChangeTextDoNotShare() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "USE_DEFINES\n");
    const Variant one{ "Root.hlsl", "ONE" }, two{ "Root.hlsl", "TWO" };
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Text(Run(store, fixture, one)).find("ONE") != std::string::npos);
        const auto result = Run(store, fixture, two);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("TWO") != std::string::npos);
    });
}

void TestCorruptArtifactCompilesAgain() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    const auto packs = PackFiles(fixture.cache());
    CHECK(packs.size() == 1);
    const auto pack = packs.front();
    // Flip the last byte, inside the only record, keeping the length. A length check alone would accept this.
    auto bytes = ReadFile(pack);
    const auto intact = bytes;
    bytes.back() ^= 0x55;
    WriteFile(pack, bytes);
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.miss == ShaderStoreMiss::ArtifactInvalid);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(!result.binary.empty());
        CHECK(g_compiles == 1);
    });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit); });
    // The rebuild was appended. The damaged record is dead bytes for compaction.
    CHECK(fs::file_size(pack) > intact.size());
    // A truncated pack and a deleted pack behave the same way.
    WriteFile(pack, intact.substr(0, 26));
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
    std::error_code ec;
    fs::remove_all(fixture.cache() / "packs", ec);
    Boot(fixture, [&](ShaderStore& store) {
        // The startup says what it lost, and drops the variant record that pointed at it.
        CHECK(store.IndexInfo().droppedAtStart == 1);
        CHECK(store.IndexInfo().orphanVariantsAtStart == 1);
        const auto result = Run(store, fixture);
        CHECK(result.miss == ShaderStoreMiss::NoRecord);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(!result.binary.empty());
    });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit); });
}

void TestCorruptIndexSlotFallsBack() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    // Both slots now hold Root's record. Damage one, then the other: either alone is enough.
    for (const auto* slot : { "index.a", "index.b" }) {
        const auto path = fixture.cache() / slot;
        CHECK(fs::exists(path));
        const auto intact = ReadFile(path);
        auto bytes = intact;
        bytes[bytes.size() / 2] ^= 0x55;
        WriteFile(path, bytes);
        {
            ResetCounts();
            ShaderStore store(fixture.Options());
            CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
            CHECK(g_preprocesses == 0);
        }
        // Build both slots again for the next round.
        std::error_code ec;
        fs::remove(fixture.cache() / "index.a", ec);
        fs::remove(fixture.cache() / "index.b", ec);
        Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
        Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    }
    // Garbage in both slots: no crash, and still no compile.
    WriteFile(fixture.cache() / "index.a", "garbage");
    WriteFile(fixture.cache() / "index.b", std::string(100000, 'x'));
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(g_compiles == 0);
    });
}

void TestRememberedCompileFailures() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Common.hlsli\"\ncompile_error\n");
    WriteFile(fixture.shaders() / "Common.hlsli", "common\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Failed);
        CHECK(result.diagnostics == "compile error");
        CHECK(g_compiles == 1);
    });
    // The same inputs fail the same way. Nothing runs and the message is kept.
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Failed);
        CHECK(result.failureFromCache);
        CHECK(result.diagnostics == "compile error");
        CHECK(g_compiles == 0);
        CHECK(g_preprocesses == 0);
    });
    // Fixing a file clears it.
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Common.hlsli\"\nfine\n");
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
}

void TestRememberedPreprocessFailures() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Missing.hlsli\"\n");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Failed);
        CHECK(g_preprocesses == 1);
    });
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).failureFromCache);
        CHECK(g_preprocesses == 0);
    });
    // Adding the file that was missing retries, because its absence was recorded.
    WriteFile(fixture.shaders() / "Missing.hlsli", "now here\n");
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
    // An #error is remembered too.
    WriteFile(fixture.shaders() / "Root.hlsl", "#error nope\n");
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Failed); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).failureFromCache); });
}

void TestTransientFailureIsNotRemembered() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, {}, {}, nullptr, true).outcome == ShaderStoreOutcome::Failed); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
}

void TestDebugBuildsDoNotAbsorbOrShare() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    const Variant debug{ "Root.hlsl", "", "", true };
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, debug).outcome == ShaderStoreOutcome::Compiled); });
    // A comment edit changes the embedded source, so a debug build must rebuild.
    WriteFile(fixture.shaders() / "Common.hlsli", "common code // comment\n");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, debug).outcome == ShaderStoreOutcome::Compiled);
        CHECK(g_compiles == 1);
    });
    // Reverting finds the old artifact.
    WriteFile(fixture.shaders() / "Common.hlsli", "common code\n");
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, debug).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(g_compiles == 0);
    });
    // Two defines with the same text share nothing in debug.
    const Variant debugTwo{ "Root.hlsl", "UNUSED", "", true };
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, debugTwo).outcome == ShaderStoreOutcome::Compiled); });
}

void TestGeneratedRootIsTrackedByItsBytes() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Common.hlsli", "common\n");
    const std::string plain = "#include \"Common.hlsli\"\nrewrite one\n";
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, {}, {}, &plain).outcome == ShaderStoreOutcome::Compiled); });
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, {}, {}, &plain).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
    });
    const std::string other = "#include \"Common.hlsli\"\nrewrite two\n";
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture, {}, {}, &other);
        CHECK(result.miss == ShaderStoreMiss::RootChanged);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("rewrite two") != std::string::npos);
    });
}

void TestFactsAreCheckedAtEachLookup() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    std::string used = "folder one", unused = "a";
    const auto run = [&](ShaderStore& store, bool answers = true) {
        FakeBuild build({ fixture.shaders() }, {});
        build.facts = { { "used", used } };
        ShaderVariantRequest request;
        request.compileConfigKey = ConfigKeyOf({});
        request.variantKey = VariantKeyOf({});
        request.format = 1;
        request.rootPath = fixture.shaders() / "Root.hlsl";
        request.build = &build;
        if (answers) request.fact = [&](std::string_view name) { return name == "used" ? used : unused; };
        return store.Resolve(request);
    };
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(run(store).outcome == ShaderStoreOutcome::Compiled);
        CHECK(run(store).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 1);
    });
    // A fact the build did not note is nothing to it.
    unused = "b";
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(run(store).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
        // One it noted preprocesses again, and the same text needs no compile. No generation has to pass.
        used = "folder two";
        const auto changed = run(store);
        CHECK(changed.miss == ShaderStoreMiss::DependencyChanged);
        CHECK(changed.changedFile.find("used") != std::string::npos);
        CHECK(g_preprocesses == 1 && g_compiles == 0);
        CHECK(run(store).outcome == ShaderStoreOutcome::Hit);
        // A request that cannot answer does not trust the record.
        CHECK(run(store, false).miss == ShaderStoreMiss::DependencyChanged);
        CHECK(g_compiles == 0);
        // Facts are no files to watch.
        store.ForEachDependency(VariantKeyOf({}), [](const fs::path& path) { CHECK(path.string().find("used") == std::string::npos); });
    });
}

void TestMovingTheFolderInvalidatesNothing() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    Fixture moved;
    fs::remove_all(moved.folder);
    fs::rename(fixture.folder, moved.folder);
    Boot(moved, [&](ShaderStore& store) {
        CHECK(Run(store, moved).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_preprocesses == 0);
    });
}

void TestHotReloadSeesEditsInTheNextGeneration() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled);
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        // The snapshot holds this generation's view, so an edit waits for the next generation.
        WriteFile(fixture.shaders() / "Common.hlsli", "edited\n");
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        store.BeginGeneration();
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Text(result).find("edited") != std::string::npos);
    });
}

void TestForEachDependencyWorksAfterHits() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    // After a boot served entirely by hits, hot reload must still know the dependencies.
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        std::vector<fs::path> files;
        CHECK(store.ForEachDependency(VariantKeyOf({}), [&](const fs::path& path) { files.push_back(path); }));
        CHECK(files.size() == 1);
        CHECK(fs::exists(files[0]));
        CHECK(!store.ForEachDependency(ShaderStoreHash{ 1, 2 }, [](const fs::path&) {}));
    });
}

void TestDependencySetsAreShared() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) {
        for (int i = 0; i < 20; ++i) Run(store, fixture, Variant{ "Root.hlsl", "D" + std::to_string(i) });
        const auto info = store.IndexInfo();
        CHECK(info.variants == 20);
        CHECK(info.dependencySets == 1);
        CHECK(info.files == 1);
        // All twenty read each file only once.
        CHECK(store.Stats().sourceFilesRead == 2);
    });
    // A boot of hits reads each source once and preprocesses nothing.
    Boot(fixture, [&](ShaderStore& store) {
        for (int i = 0; i < 20; ++i) CHECK(Run(store, fixture, Variant{ "Root.hlsl", "D" + std::to_string(i) }).outcome == ShaderStoreOutcome::Hit);
        CHECK(store.Stats().sourceFilesRead == 2);
        CHECK(g_preprocesses == 0);
    });
}

void TestEvictionKeepsWhatIsInUse() {
    Fixture fixture;
    const auto write = [&](const std::string& name) { WriteFile(fixture.shaders() / (name + ".hlsl"), name + std::string(4000, 'x') + "\n"); };
    write("Old");
    write("Live");
    auto options = fixture.Options();
    options.maxBytes = 1;  // Everything is over the cap.
    options.keepGenerations = 2;
    const Variant old{ "Old.hlsl" }, live{ "Live.hlsl" };
    Boot(options, [&](ShaderStore& store) { Run(store, fixture, old); Run(store, fixture, live); });
    // Live is used in every start after this, so it must never rebuild, even over the cap.
    for (int start = 0; start < 5; ++start) {
        Boot(options, [&](ShaderStore& store) {
            CHECK(Run(store, fixture, live).outcome == ShaderStoreOutcome::Hit);
            CHECK(g_compiles == 0);
        });
    }
    // Old went unused for longer than keepGenerations, so it is gone.
    Boot(options, [&](ShaderStore& store) {
        CHECK(Run(store, fixture, old).outcome == ShaderStoreOutcome::Compiled);
        CHECK(Run(store, fixture, live).outcome == ShaderStoreOutcome::Hit);
    });
}

void TestNotPersistentTouchesNoDisk() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    auto options = fixture.Options();
    options.persistent = false;
    Boot(options, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        CHECK(result.miss == ShaderStoreMiss::Disabled);
        CHECK(!result.binary.empty());
    });
    CHECK(!fs::exists(fixture.cache()));
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
    // A session with the setting off deletes nothing.
    Boot(options, [&](ShaderStore& store) { Run(store, fixture); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit); });
}

void TestSecondInstanceDoesNotSaveTheIndex() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    ShaderStore owner(fixture.Options());
    CHECK(owner.OwnsIndex());
    Run(owner, fixture);
    owner.Flush();
#if defined(_WIN32)
    const auto before = ReadFile(fixture.cache() / "index.a");
    {
        ShaderStore second(fixture.Options());
        CHECK(!second.OwnsIndex());
        // It can still use the shared artifacts.
        CHECK(Run(second, fixture).outcome == ShaderStoreOutcome::Hit);
        second.Flush();
    }
    CHECK(ReadFile(fixture.cache() / "index.a") == before);
    CHECK(!fs::exists(fixture.cache() / "index.b"));
#endif
}

void TestClearKeepsOrDropsArtifacts() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); store.ClearIndex(); });
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Absorbed);
        store.Clear();
    });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
}

void TestSavedArtifactOutlivesTheStore() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    ShaderStoreArtifact compiled, hit;
    std::vector<std::byte> expected, bytes;
    CHECK(!compiled && !compiled.Read(bytes));
    Boot(fixture, [&](ShaderStore& store) {
        auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Compiled);
        compiled = result.saved;
        expected = result.binary;
        CHECK(compiled && compiled.Read(bytes) && bytes == expected);
    });
    Boot(fixture, [&](ShaderStore& store) {
        auto result = Run(store, fixture);
        CHECK(result.outcome == ShaderStoreOutcome::Hit);
        hit = result.saved;
        CHECK(hit && hit.Read(bytes) && bytes == expected);
        store.RemoveArtifact(result.compileKey);
        CHECK(hit.Read(bytes) && bytes == expected);
        store.Clear();
        CHECK(hit.Read(bytes) && bytes == expected);
    });
    CHECK(hit.Read(bytes) && bytes == expected);
    CHECK(compiled.Read(bytes) && bytes == expected);
    // Nothing on disk: the result names nothing.
    auto options = fixture.Options();
    options.persistent = false;
    Boot(options, [&](ShaderStore& store) { CHECK(!Run(store, fixture).saved); });
}

void TestConcurrentRequestsCompileOnce() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    ResetCounts();
    ShaderStore store(fixture.Options());
    std::vector<std::thread> threads;
    std::atomic<int> empty{};
    // Eight variants, all with the same text, across many threads.
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 25; ++i)
                if (Run(store, fixture, Variant{ "Root.hlsl", "D" + std::to_string((t + i) % 8) }).binary.empty()) ++empty;
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(empty == 0);
    CHECK(g_compiles == 1);
    CHECK(store.Stats().requests == 200);
    CHECK(store.IndexInfo().variants == 8);
}

void TestSaverRunsInTheBackground() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    auto options = fixture.Options();
    options.saveInterval = std::chrono::milliseconds(10);
    // The host's delayed tasks: a thread per task, which outlives the store harmlessly (a save holds the store only while it runs).
    // Shared: a save that runs as the test ends may still schedule the next.
    const auto scheduled = std::make_shared<std::atomic<int>>(0);
    options.scheduleAfter = [scheduled](std::chrono::milliseconds delay, std::function<void()> task) {
        ++*scheduled;
        std::thread([delay, task = std::move(task)] { std::this_thread::sleep_for(delay); task(); }).detach();
        return true;
    };
    ShaderStore store(options);
    Run(store, fixture);
    // A process killed now keeps its work, because the index was saved without Flush or the destructor.
    for (int i = 0; i < 500 && store.IndexInfo().savedBytes == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(store.IndexInfo().savedBytes > 0);
    CHECK(*scheduled > 0);
}

void TestRememberedDiagnosticsAreCapped() {
    Fixture fixture;
    // A long message, as a broken header gives. The first run reports it all; what is remembered is cut short.
    std::string source;
    for (int i = 0; i < 2000; ++i) source += "#include \"Missing" + std::to_string(i) + ".hlsli\"\n";
    WriteFile(fixture.shaders() / "Root.hlsl", "#error " + std::string(100000, 'x') + "\n");
    size_t firstSize = 0;
    Boot(fixture, [&](ShaderStore& store) { firstSize = Run(store, fixture).diagnostics.size(); });
    CHECK(firstSize > 100000);
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.failureFromCache);
        CHECK(!result.diagnostics.empty());
        CHECK(result.diagnostics.size() <= 4096);
    });
    CHECK(fs::file_size(fixture.cache() / "index.a") < 20000);
}

void TestStartupReportsWhatItFound() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "A.hlsl", Noise(8000, 1));
    WriteFile(fixture.shaders() / "B.hlsl", Noise(8000, 2));
    const Variant a{ "A.hlsl" }, b{ "B.hlsl" };
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(store.MeasureArtifacts().count == 0);
        Run(store, fixture, a);
        Run(store, fixture, b);
        CHECK(store.MeasureArtifacts().count == 2);
        CHECK(store.MeasureArtifacts().bytes > 8000);
    });
    Boot(fixture, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.artifactsAtStart == 2);
        CHECK(info.artifactBytesAtStart > 8000);
        CHECK(info.artifactsEvicted == 0);
        CHECK(info.overCapBytes == 0);
    });
    // Over the cap, but used by the last start: kept, and reported so the host can warn.
    auto options = fixture.Options();
    options.maxBytes = 1;
    Boot(options, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.artifactsEvicted == 0);
        CHECK(info.overCapBytes > 8000);
        CHECK(Run(store, fixture, a).outcome == ShaderStoreOutcome::Hit);
    });
}

void TestEachFileIsReadOncePerGeneration() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"A.hlsli\"\n#include \"B.hlsli\"\n");
    WriteFile(fixture.shaders() / "A.hlsli", "a\n");
    WriteFile(fixture.shaders() / "B.hlsli", "b\n");
    constexpr uint64_t kFiles = 3;
    const auto hammer = [&](ShaderStore& store) {
        std::vector<std::thread> threads;
        std::atomic<bool> go{};
        for (int t = 0; t < 16; ++t) {
            threads.emplace_back([&, t] {
                while (!go) std::this_thread::yield();
                for (int i = 0; i < 10; ++i) Run(store, fixture, Variant{ "Root.hlsl", "D" + std::to_string((t + i) % 16) });
            });
        }
        go = true;
        for (auto& thread : threads) thread.join();
    };
    // Threads race for the same files on a cold boot and on a boot of hits. Neither may read a file twice.
    Boot(fixture, [&](ShaderStore& store) { hammer(store); CHECK(store.Stats().sourceFilesRead == kFiles); });
    Boot(fixture, [&](ShaderStore& store) {
        hammer(store);
        CHECK(store.Stats().sourceFilesRead == kFiles);
        CHECK(store.Stats().hits == 160);
        // A new generation reads each file once more.
        store.BeginGeneration();
        hammer(store);
        CHECK(store.Stats().sourceFilesRead == kFiles * 2);
    });
}

void TestRemoveArtifactRebuildsOnce() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) {
        const auto first = Run(store, fixture);
        CHECK(first.outcome == ShaderStoreOutcome::Compiled);
        // A host found the bytes unusable, so it asks for them to be dropped.
        store.RemoveArtifact(first.compileKey);
        const auto second = Run(store, fixture);
        CHECK(second.miss == ShaderStoreMiss::ArtifactInvalid);
        CHECK(second.outcome == ShaderStoreOutcome::Compiled);
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_compiles == 2);
    });
}

void TestGenerationMoves() {
    Fixture fixture;
    ShaderStore store(fixture.Options());
    const auto before = store.Generation();
    store.BeginGeneration();
    CHECK(store.Generation() != before);
}

void TestSummaryNamesTheCause() {
    // The summary is what a user's log shows, so it must say what happened and why.
    Fixture fixture;
    WriteBasicShaders(fixture);
    Boot(fixture, [&](ShaderStore& store) { Run(store, fixture); });
    WriteFile(fixture.shaders() / "Common.hlsli", "changed\n");
    Boot(fixture, [&](ShaderStore& store) {
        Run(store, fixture);
        const auto summary = store.Summary();
        CHECK(summary.find("1 compiled") != std::string::npos);
        CHECK(summary.find("1 dependency changed") != std::string::npos);
        CHECK(summary.find("shaders/common.hlsli") != std::string::npos);
    });
}

void TestPathsOutsideTheRootStillWork() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Outside.hlsli\"\n");
    const auto outside = fixture.folder / "Elsewhere";
    WriteFile(outside / "Outside.hlsli", "outside one\n");
    const std::vector<fs::path> search{ outside };
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, {}, search).outcome == ShaderStoreOutcome::Compiled); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, {}, search).outcome == ShaderStoreOutcome::Hit); });
    WriteFile(outside / "Outside.hlsli", "outside two\n");
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture, {}, search).outcome == ShaderStoreOutcome::Compiled); });
}

void TestNonAsciiPaths() {
    Fixture fixture;
    const fs::path name = fs::path(u8"R\u00f6\u00f6t\u65e5\u672c.hlsl");
    WriteFile(fixture.shaders() / name, "#include \"Common.hlsli\"\nmain\n");
    WriteFile(fixture.shaders() / "Common.hlsli", "common\n");
    Variant variant;
    variant.rootName = reinterpret_cast<const char*>(name.u8string().c_str());
    FakeBuild build({ fixture.shaders() }, "");
    ShaderVariantRequest request;
    request.compileConfigKey = ConfigKeyOf(variant);
    request.variantKey = VariantKeyOf(variant);
    request.format = 1;
    request.rootPath = fixture.shaders() / name;
    request.build = &build;
    Boot(fixture, [&](ShaderStore& store) { CHECK(store.Resolve(request).outcome == ShaderStoreOutcome::Compiled); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(store.Resolve(request).outcome == ShaderStoreOutcome::Hit); });
    // A non-ASCII include is recorded, read back and invalidated like any other.
    WriteFile(fixture.shaders() / name, "#include \"Common.hlsli\"\nedited\n");
    Boot(fixture, [&](ShaderStore& store) { CHECK(store.Resolve(request).outcome == ShaderStoreOutcome::Compiled); });
}

void TestEmptyIncludeIsNotMissing() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Empty.hlsli\"\nmain\n");
    WriteFile(fixture.shaders() / "Empty.hlsli", "");
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled); });
    Boot(fixture, [&](ShaderStore& store) { CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit); });
    fs::remove(fixture.shaders() / "Empty.hlsli");
    Boot(fixture, [&](ShaderStore& store) {
        const auto result = Run(store, fixture);
        CHECK(result.miss == ShaderStoreMiss::DependencyChanged);
        CHECK(result.outcome == ShaderStoreOutcome::Failed);
    });
}

void TestKeysSeparateFields() {
    ShaderKeyBuilder one, two, three;
    one.Add(std::string_view("A")).Add(std::string_view("BC"));
    two.Add(std::string_view("AB")).Add(std::string_view("C"));
    three.Add(std::string_view("A")).Add(std::string_view("BC"));
    CHECK(!(one.Finish() == two.Finish()));
    CHECK(one.Finish() == three.Finish());
    CHECK(one.Finish().ToHex().size() == 32);
}

void TestCanonicalText() {
    const std::string a = "#line 1 \"a.hlsl\"\nfloat x;\n\n   \n# 12 \"b.hlsl\"\nfloat y;\n";
    const std::string b = "float x;\n#line 99 \"c.hlsl\"\nfloat y;\n";
    CHECK(CanonicalizePreprocessedText(a) == CanonicalizePreprocessedText(b));
    CHECK(CanonicalizePreprocessedText(a) == "float x;\nfloat y;\n");
    // Other directives are real input and must stay.
    CHECK(CanonicalizePreprocessedText("#pragma warning(disable: 1)\nfloat x;\n") == "#pragma warning(disable: 1)\nfloat x;\n");
}


void TestArtifactsRoundTripCompressed() {
    Fixture fixture;
    // One artifact that compresses well, as SPIR-V does, and one that does not.
    WriteFile(fixture.shaders() / "Plain.hlsl", std::string(50000, 'x') + "\nend\n");
    WriteFile(fixture.shaders() / "Noisy.hlsl", Noise(20000, 7));
    const Variant plain{ "Plain.hlsl" }, noisy{ "Noisy.hlsl" };
    std::string plainText, noisyText;
    Boot(fixture, [&](ShaderStore& store) {
        plainText = Text(Run(store, fixture, plain));
        noisyText = Text(Run(store, fixture, noisy));
        CHECK(plainText.size() > 50000);
        // In the same start, the bytes come back from the pack.
        CHECK(Text(Run(store, fixture, plain)) == plainText);
        const auto info = store.IndexInfo();
        CHECK(info.artifacts == 2);
        CHECK(info.rawBytes == plainText.size() + noisyText.size());
        CHECK(info.storedBytes < noisyText.size() + plainText.size() / 20);
    });
    CHECK(PackFiles(fixture.cache()).size() == 1);
    CHECK(!fs::exists(fixture.cache() / "cas"));
    CHECK(PackBytes(fixture.cache()) < noisyText.size() + plainText.size() / 10);
    Boot(fixture, [&](ShaderStore& store) {
        const auto a = Run(store, fixture, plain);
        const auto b = Run(store, fixture, noisy);
        CHECK(a.outcome == ShaderStoreOutcome::Hit && Text(a) == plainText);
        CHECK(b.outcome == ShaderStoreOutcome::Hit && Text(b) == noisyText);
    });
    // Level zero stores new artifacts raw and still reads the compressed ones.
    WriteFile(fixture.shaders() / "Raw.hlsl", std::string(30000, 'y') + "\n");
    auto options = fixture.Options();
    options.compressionLevel = 0;
    std::string rawText;
    const auto packBytes = PackBytes(fixture.cache());
    Boot(options, [&](ShaderStore& store) {
        CHECK(Text(Run(store, fixture, plain)) == plainText);
        rawText = Text(Run(store, fixture, Variant{ "Raw.hlsl" }));
    });
    CHECK(PackBytes(fixture.cache()) >= packBytes + rawText.size());
    Boot(fixture, [&](ShaderStore& store) { CHECK(Text(Run(store, fixture, Variant{ "Raw.hlsl" })) == rawText); });
}

void TestPacksRollOver() {
    Fixture fixture;
    auto options = fixture.Options();
    options.packBytes = 4096;
    std::vector<std::string> texts;
    Boot(options, [&](ShaderStore& store) {
        for (int i = 0; i < 20; ++i) {
            WriteFile(fixture.shaders() / ("S" + std::to_string(i) + ".hlsl"), Noise(1000, 100 + i));
            texts.push_back(Text(Run(store, fixture, Variant{ "S" + std::to_string(i) + ".hlsl" })));
        }
    });
    const auto packs = PackFiles(fixture.cache());
    CHECK(packs.size() >= 5);
    for (const auto& pack : packs) CHECK(fs::file_size(pack) <= 4096);
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().packsAtStart == packs.size());
        CHECK(store.IndexInfo().recoveredAtStart == 0);
        for (int i = 0; i < 20; ++i) {
            const auto result = Run(store, fixture, Variant{ "S" + std::to_string(i) + ".hlsl" });
            CHECK(result.outcome == ShaderStoreOutcome::Hit);
            CHECK(Text(result) == texts[i]);
        }
        CHECK(g_compiles == 0);
    });
}

void TestKilledProcessKeepsItsAppends() {
    Fixture fixture;
    for (const auto* name : { "A", "B", "C", "D" }) WriteFile(fixture.shaders() / (std::string(name) + ".hlsl"), Noise(2000, name[0]));
    const Variant a{ "A.hlsl" }, b{ "B.hlsl" }, c{ "C.hlsl" }, d{ "D.hlsl" };
    std::optional<IndexCopy> saved;
    Boot(fixture, [&](ShaderStore& store) {
        Run(store, fixture, a);
        store.Flush();
        saved.emplace(fixture.cache());
        Run(store, fixture, b);
        Run(store, fixture, c);
    });
    // The process was killed before it saved again: the index knows only A, and the last append was torn.
    saved->Restore();
    const auto pack = PackFiles(fixture.cache()).back();
    const auto bytes = ReadFile(pack);
    WriteFile(pack, bytes + bytes.substr(16, 40));
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().recoveredAtStart == 2);
        CHECK(Run(store, fixture, a).outcome == ShaderStoreOutcome::Hit);
        // B's and C's records were lost with the index, but their artifacts were read from the pack's tail.
        CHECK(Run(store, fixture, b).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(Run(store, fixture, c).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(g_compiles == 0);
        // A new artifact goes over the torn record.
        CHECK(Run(store, fixture, d).outcome == ShaderStoreOutcome::Compiled);
    });
    Boot(fixture, [&](ShaderStore& store) {
        for (const auto& variant : { a, b, c, d }) CHECK(Run(store, fixture, variant).outcome == ShaderStoreOutcome::Hit);
        CHECK(g_compiles == 0);
    });
    // Killed in the middle of writing a record: that one artifact is rebuilt, and the one before it is kept.
    WriteFile(fixture.shaders() / "E.hlsl", Noise(2000, 'E'));
    WriteFile(fixture.shaders() / "F.hlsl", Noise(2000, 'F'));
    const Variant e{ "E.hlsl" }, f{ "F.hlsl" };
    Boot(fixture, [&](ShaderStore& store) {
        Run(store, fixture, a);
        store.Flush();
        saved.emplace(fixture.cache());
        Run(store, fixture, e);
        Run(store, fixture, f);
    });
    saved->Restore();
    const auto last = PackFiles(fixture.cache()).back();
    fs::resize_file(last, fs::file_size(last) - 500);
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().recoveredAtStart == 1);
        CHECK(Run(store, fixture, e).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(Run(store, fixture, f).outcome == ShaderStoreOutcome::Compiled);
        CHECK(g_compiles == 1);
    });
    Boot(fixture, [&](ShaderStore& store) {
        for (const auto& variant : { a, b, c, d, e, f }) CHECK(Run(store, fixture, variant).outcome == ShaderStoreOutcome::Hit);
    });
}

void TestConcurrentWritersAppend() {
    Fixture fixture;
    // The defines reach the text, so every variant is its own artifact.
    WriteFile(fixture.shaders() / "Root.hlsl", "USE_DEFINES\n" + Noise(600, 3));
    auto options = fixture.Options();
    options.packBytes = 8192;  // Many rollovers while threads append.
    constexpr int kThreads = 16, kPerThread = 20;
    std::vector<std::string> texts(kThreads * kPerThread);
    const auto hammer = [&](ShaderStore& store, ShaderStoreOutcome expected) {
        std::vector<std::thread> threads;
        std::atomic<bool> go{};
        std::atomic<int> wrong{};
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                while (!go) std::this_thread::yield();
                for (int i = 0; i < kPerThread; ++i) {
                    const int n = t * kPerThread + i;
                    const auto result = Run(store, fixture, Variant{ "Root.hlsl", "DEFINE_" + std::to_string(n) });
                    const auto text = Text(result);
                    if (result.outcome != expected || text.find("DEFINE_" + std::to_string(n) + "\n") == std::string::npos) ++wrong;
                    if (expected == ShaderStoreOutcome::Compiled) texts[n] = text;
                    else if (texts[n] != text) ++wrong;
                }
            });
        }
        go = true;
        for (auto& thread : threads) thread.join();
        CHECK(wrong == 0);
    };
    Boot(options, [&](ShaderStore& store) {
        hammer(store, ShaderStoreOutcome::Compiled);
        CHECK(g_compiles == kThreads * kPerThread);
        CHECK(store.Stats().notSaved == 0);
        CHECK(store.IndexInfo().artifacts == kThreads * kPerThread);
    });
    CHECK(PackFiles(fixture.cache()).size() > 4);
    Boot(options, [&](ShaderStore& store) {
        hammer(store, ShaderStoreOutcome::Hit);
        CHECK(g_compiles == 0);
        CHECK(g_preprocesses == 0);
    });
}

void TestCompactionReclaimsSpace() {
    Fixture fixture;
    auto options = fixture.Options();
    options.packBytes = 4096;
    constexpr int kCount = 30, kKept = 5;
    std::vector<ShaderStoreHash> keys;
    std::vector<std::string> texts;
    const auto variant = [](int i) { return Variant{ "S" + std::to_string(i) + ".hlsl" }; };
    Boot(options, [&](ShaderStore& store) {
        for (int i = 0; i < kCount; ++i) {
            WriteFile(fixture.shaders() / variant(i).rootName, Noise(1000, 500 + i));
            const auto result = Run(store, fixture, variant(i));
            keys.push_back(result.compileKey);
            texts.push_back(Text(result));
        }
    });
    const uint64_t before = PackBytes(fixture.cache());
    // Most artifacts become dead bytes. Nothing is reclaimed until the next start.
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().packsCompacted == 0);
        for (int i = kKept; i < kCount; ++i) store.RemoveArtifact(keys[i]);
    });
    CHECK(PackBytes(fixture.cache()) == before);
    Boot(options, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.packsCompacted > 0);
        CHECK(info.reclaimedBytes > 0);
        CHECK(info.artifacts == kKept);
        CHECK(store.MeasureArtifacts().bytes < before / 2);
        for (int i = 0; i < kKept; ++i) {
            const auto result = Run(store, fixture, variant(i));
            CHECK(result.outcome == ShaderStoreOutcome::Hit);
            CHECK(Text(result) == texts[i]);
        }
        CHECK(g_compiles == 0);
        // Their variant records went at startup with the artifacts.
        CHECK(info.orphanVariantsAtStart == kCount - kKept);
        for (int i = kKept; i < kCount; ++i) CHECK(Run(store, fixture, variant(i)).miss == ShaderStoreMiss::NoRecord);
    });
    CHECK(PackBytes(fixture.cache()) < before * 2);
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().packsCompacted == 0);
        for (int i = 0; i < kCount; ++i) CHECK(Text(Run(store, fixture, variant(i))) == texts[i]);
        CHECK(g_compiles == 0);
    });
    // Killed during compaction: the copies are in a pack the index does not know, and the old pack is still there.
    const auto first = PackFiles(fixture.cache()).front();
    auto copy = ReadFile(first);
    const uint32_t id = 0x999;
    std::memcpy(copy.data() + 8, &id, sizeof(id));
    WriteFile(fixture.cache() / "packs" / "00000999.pack", copy);
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().packsCompacted >= 1);
        for (int i = 0; i < kCount; ++i) CHECK(Run(store, fixture, variant(i)).outcome == ShaderStoreOutcome::Hit);
    });
    CHECK(!fs::exists(first));
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().packsCompacted == 0);
        for (int i = 0; i < kCount; ++i) CHECK(Text(Run(store, fixture, variant(i))) == texts[i]);
    });
}

void TestEvictionCompactsThePacks() {
    Fixture fixture;
    auto options = fixture.Options();
    options.packBytes = 4096;
    options.keepGenerations = 1;
    std::vector<std::string> texts;
    Boot(options, [&](ShaderStore& store) {
        for (int i = 0; i < 20; ++i) {
            WriteFile(fixture.shaders() / ("S" + std::to_string(i) + ".hlsl"), Noise(1000, 900 + i));
            texts.push_back(Text(Run(store, fixture, Variant{ "S" + std::to_string(i) + ".hlsl" })));
        }
    });
    // Only S0 is used from now on. Over a small cap, the rest go, and their packs with them.
    Boot(options, [&](ShaderStore& store) { CHECK(Run(store, fixture, Variant{ "S0.hlsl" }).outcome == ShaderStoreOutcome::Hit); });
    options.maxBytes = 1000;
    Boot(options, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.artifactsEvicted == 19);
        CHECK(info.packsCompacted > 0);
        CHECK(store.MeasureArtifacts().bytes < 4096 * 2);
        const auto result = Run(store, fixture, Variant{ "S0.hlsl" });
        CHECK(result.outcome == ShaderStoreOutcome::Hit);
        CHECK(Text(result) == texts[0]);
    });
}

// A store installed with the product: read before anything is built, under the same rules, and never written.
void TestShippedStoreIsReadFirst() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    WriteFile(fixture.shaders() / "Other.hlsl", "other\n");
    // Two stores: each variant is in one of them.
    auto shippedOptions = fixture.Options();
    shippedOptions.cacheDirectory = fixture.folder / "Shipped" / "first";
    std::string text;
    Boot(shippedOptions, [&](ShaderStore& store) { text = Text(Run(store, fixture)); });
    auto secondOptions = fixture.Options();
    secondOptions.cacheDirectory = fixture.folder / "Shipped" / "second";
    Boot(secondOptions, [&](ShaderStore& store) { Run(store, fixture, Variant{ "Other.hlsl" }); });
    const auto shippedBytes = PackBytes(shippedOptions.cacheDirectory);
    auto options = fixture.Options();
    options.shippedDirectory = fixture.folder / "Shipped";
    Boot(options, [&](ShaderStore& store) {
        const auto hit = Run(store, fixture);
        CHECK(hit.outcome == ShaderStoreOutcome::Hit);
        CHECK(Text(hit) == text);
        CHECK(Run(store, fixture, Variant{ "Other.hlsl" }).outcome == ShaderStoreOutcome::Hit);
        CHECK(store.Stats().shippedHits == 2);
        CHECK(store.Stats().preprocessed == 0);
        CHECK(store.IndexInfo().shippedVariants == 2);
        CHECK(store.IndexInfo().artifacts == 0);
        std::vector<std::byte> binary;
        CHECK(store.ReadArtifact(hit.compileKey, 1, binary));
        int files = 0;
        CHECK(store.ForEachDependency(VariantKeyOf(Variant{}), [&](const fs::path&) { ++files; }));
        CHECK(files >= 1);
        // Same text from changed files: found by its text, and kept here so the record outlives the shipped store.
        WriteFile(fixture.shaders() / "Common.hlsli", "common code// edited\n");
        store.BeginGeneration();
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(store.IndexInfo().artifacts == 1);
        // New text compiles, and only into the own store.
        WriteFile(fixture.shaders() / "Common.hlsli", "new code\n");
        store.BeginGeneration();
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Compiled);
    });
    CHECK(PackBytes(shippedOptions.cacheDirectory) == shippedBytes);
    // The shipped store is gone: what this store recorded still stands.
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        CHECK(Run(store, fixture, Variant{ "Other.hlsl" }).outcome == ShaderStoreOutcome::Compiled);
    });
}

// A shipped record is good only while the facts its build noted hold, as this store's own records are.
void TestShippedStoreChecksFacts() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    std::string value = "one";
    const auto run = [&](ShaderStore& store) {
        FakeBuild build({ fixture.shaders() }, "");
        build.facts = { { "used", value } };
        ShaderVariantRequest request;
        request.compileConfigKey = ConfigKeyOf({});
        request.variantKey = VariantKeyOf({});
        request.format = 1;
        request.rootPath = fixture.shaders() / "Root.hlsl";
        request.build = &build;
        request.fact = [&](std::string_view) { return value; };
        return store.Resolve(request);
    };
    // One shipped store: a folder in the shipped directory.
    auto shippedOptions = fixture.Options();
    shippedOptions.cacheDirectory = fixture.folder / "Shipped" / "a";
    Boot(shippedOptions, [&](ShaderStore& store) { run(store); });
    auto options = fixture.Options();
    options.shippedDirectory = fixture.folder / "Shipped";
    Boot(options, [&](ShaderStore& store) {
        CHECK(run(store).outcome == ShaderStoreOutcome::Hit);
        value = "two";
        CHECK(run(store).outcome != ShaderStoreOutcome::Hit);
        CHECK(store.Stats().shippedHits == 1);
    });
}

void TestProtectedSetMayUseShippedArtifacts() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    WriteFile(fixture.shaders() / "Other.hlsl", "other\n");
    auto shippedOptions = fixture.Options();
    shippedOptions.cacheDirectory = fixture.folder / "Shipped" / "a";
    Boot(shippedOptions, [&](ShaderStore& store) { Run(store, fixture); });
    auto options = fixture.Options();
    options.shippedDirectory = fixture.folder / "Shipped";
    Boot(options, [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        CHECK(Run(store, fixture).outcome == ShaderStoreOutcome::Hit);
        CHECK(Run(store, fixture, Variant{ "Other.hlsl" }).outcome == ShaderStoreOutcome::Compiled);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
    });
}

void TestReadOnlyStoreWritesNothing() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    WriteFile(fixture.shaders() / "Other.hlsl", "other\n");
    std::string text;
    Boot(fixture, [&](ShaderStore& store) { text = Text(Run(store, fixture)); });
    const auto pack = PackFiles(fixture.cache()).front();
    const auto packBefore = ReadFile(pack);
    auto options = fixture.Options();
    options.readOnly = true;
    {
        ResetCounts();
        ShaderStore reader(options);
        CHECK(!reader.OwnsIndex());
        // A game started while the tool runs still owns the cache.
        {
            ShaderStore game(fixture.Options());
            CHECK(game.OwnsIndex());
        }
        const auto hit = Run(reader, fixture);
        CHECK(hit.outcome == ShaderStoreOutcome::Hit);
        CHECK(Text(hit) == text);
        CHECK(Run(reader, fixture, Variant{ "Other.hlsl" }).outcome == ShaderStoreOutcome::Compiled);
        CHECK(reader.Stats().notSaved == 1);
        int seen = 0;
        reader.ForEachArtifact([&](const ShaderStoreHash& key, uint8_t format, std::span<const std::byte> binary) {
            ++seen;
            CHECK(key == hit.compileKey);
            CHECK(format == 1);
            CHECK(std::string(reinterpret_cast<const char*>(binary.data()), binary.size()) == text);
        });
        CHECK(seen == 1);
        std::vector<std::byte> bytes;
        CHECK(reader.ReadArtifact(hit.compileKey, 1, bytes));
        CHECK(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == text);
        CHECK(!reader.ReadArtifact(hit.compileKey, 2, bytes));
        reader.Flush();
    }
    CHECK(ReadFile(pack) == packBefore);
    CHECK(PackFiles(fixture.cache()).size() == 1);
}

// --- The protected set ---------------------------------------------------------------------------------------------

constexpr const char* kProtectedFiles[2] = { "protected.a", "protected.b" };

Variant Numbered(int i) { return Variant{ "S" + std::to_string(i) + ".hlsl" }; }

// Writes the sources of S0 to S<count - 1>, each about 1 KB that zstd cannot shrink much.
void WriteNumbered(const Fixture& fixture, int count) {
    for (int i = 0; i < count; ++i) WriteFile(fixture.shaders() / Numbered(i).rootName, Noise(1000, 2000 + i));
}

// Requests S<first> to S<end - 1>. Returns how many of them compiled.
int RunNumbered(ShaderStore& store, const Fixture& fixture, int first, int end) {
    int compiled = 0;
    for (int i = first; i < end; ++i) compiled += Run(store, fixture, Numbered(i)).outcome == ShaderStoreOutcome::Compiled;
    return compiled;
}

void Protect(ShaderStore& store, const Fixture& fixture, int first, int end, ShaderStoreProtect mode = ShaderStoreProtect::Replace) {
    CHECK(store.BeginProtectedSet());
    RunNumbered(store, fixture, first, end);
    CHECK(store.CommitProtectedSet(mode) == ShaderStoreProtectResult::Committed);
}

// Which of S0 to S<count - 1> the store holds, as one digit each. Asked read-only, so that nothing counts as used.
std::string Held(const Fixture& fixture, const std::vector<ShaderStoreHash>& keys) {
    auto options = fixture.Options();
    options.readOnly = true;
    ShaderStore store(options);
    std::string held;
    std::vector<std::byte> bytes;
    for (const auto& key : keys) held += store.ReadArtifact(key, 1, bytes) ? '1' : '0';
    return held;
}

// Builds S0 to S<count - 1> in one start and returns their artifact keys.
std::vector<ShaderStoreHash> BuildNumbered(const Fixture& fixture, const ShaderStoreOptions& options, int count) {
    WriteNumbered(fixture, count);
    std::vector<ShaderStoreHash> keys;
    Boot(options, [&](ShaderStore& store) {
        for (int i = 0; i < count; ++i) keys.push_back(Run(store, fixture, Numbered(i)).compileKey);
    });
    return keys;
}

// Small packs and no protection by recent use: a start evicts whatever is over the limit and not protected.
ShaderStoreOptions TightOptions(const Fixture& fixture, uint64_t maxBytes) {
    auto options = fixture.Options();
    options.packBytes = 4096;
    options.keepGenerations = 0;
    options.maxBytes = maxBytes;
    return options;
}

constexpr uint64_t kUnlimited = 1ull << 30;

void TestProtectedSetSurvivesALimitBelowItsSize() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 20);
    // Interleaved in the packs with what is evicted, so that compaction has to move protected records.
    std::vector<std::string> texts;
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        for (int i = 0; i < 20; i += 4) texts.push_back(Text(Run(store, fixture, Numbered(i))));
        CHECK(g_compiles == 0);  // Hits count.
        CHECK(store.IndexInfo().protectedArtifacts == 0);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
        const auto info = store.IndexInfo();
        CHECK(info.protectedArtifacts == 5);
        CHECK(info.protectedBytes > 5 * 700);
        CHECK(info.protectedMissing == 0);
    });
    // The limit is one byte: everything else goes, whatever the number of starts, and the set stays.
    for (int start = 0; start < 6; ++start) {
        Boot(TightOptions(fixture, 1), [&](ShaderStore& store) {
            const auto info = store.IndexInfo();
            CHECK(info.artifactsEvicted == (start == 0 ? 15u : 0u));
            CHECK((info.packsCompacted > 0) == (start == 0));  // A set over the limit does not compact at every start.
            CHECK(info.overCapBytes == 0);
            CHECK(info.artifacts == 5);
            CHECK(info.protectedArtifacts == 5);
        });
    }
    CHECK(Held(fixture, keys) == "10001000100010001000");
    Boot(TightOptions(fixture, 1), [&](ShaderStore& store) {
        for (int i = 0; i < 5; ++i) {
            const auto result = Run(store, fixture, Numbered(i * 4));
            CHECK(result.outcome == ShaderStoreOutcome::Hit);  // The variants' records stayed too.
            CHECK(Text(result) == texts[i]);
        }
    });
}

void TestTheLimitCountsUnprotectedBytesOnly() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 12);
    uint64_t protectedBytes = 0;
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 8);
        protectedBytes = store.IndexInfo().protectedBytes;
    });
    // S8 to S11 are about 3.4 KB. With the protected 6.8 KB counted they would not fit 5 KB. Without, they do.
    CHECK(protectedBytes > 5000);
    Boot(TightOptions(fixture, 5000), [&](ShaderStore& store) { CHECK(store.IndexInfo().artifactsEvicted == 0); });
    CHECK(Held(fixture, keys) == std::string(12, '1'));
    // The same for compaction: a few dead bytes in a pack are no reason to rewrite it while the rest fits.
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) { store.RemoveArtifact(keys[9]); });
    Boot(TightOptions(fixture, 5000), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().artifacts == 11);
        CHECK(store.IndexInfo().packsCompacted == 0);
    });
    // Over the limit and used by recent starts: reported without the protected bytes.
    auto options = TightOptions(fixture, 1000);
    options.keepGenerations = 100;
    Boot(options, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.artifactsEvicted == 0);
        CHECK(info.overCapBytes == info.artifactBytesAtStart - protectedBytes - 1000);
    });
}

void TestAbandonedProtectedSetChangesNothing() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 9);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) { Protect(store, fixture, 0, 3); });
    const auto before = ReadFile(fixture.cache() / kProtectedFiles[0]);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 3, 6);
        store.DiscardProtectedSet();
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::NotCollecting);
        // This one is never committed: the process ends, as a failed or killed preprocess does.
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 6, 9);
        CHECK(store.IndexInfo().protectedArtifacts == 3);
    });
    CHECK(ReadFile(fixture.cache() / kProtectedFiles[0]) == before);
    CHECK(!fs::exists(fixture.cache() / kProtectedFiles[1]));
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "111000000");
}

void TestNewProtectedSetReleasesTheOld() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 10);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 4);
        // A second batch in the same process.
        Protect(store, fixture, 3, 6);
        CHECK(store.IndexInfo().protectedArtifacts == 3);
        // Add takes nothing out.
        Protect(store, fixture, 7, 8, ShaderStoreProtect::Add);
        CHECK(store.IndexInfo().protectedArtifacts == 4);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore& store) { CHECK(store.IndexInfo().artifactsEvicted == 6); });
    CHECK(Held(fixture, keys) == "0001110100");
}

void TestDamagedProtectedSetFallsBack() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 6);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 2);
        Protect(store, fixture, 2, 4);
    });
    // The newest commit was torn: the set before it holds.
    const auto newest = fixture.cache() / kProtectedFiles[1];
    const auto whole = ReadFile(newest);
    WriteFile(newest, whole.substr(0, whole.size() - 5));
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedArtifacts == 2);
        // The next commit writes over the torn slot, not over the good one.
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 4, 5);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
    });
    CHECK(ReadFile(newest).size() < whole.size());
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "000010");
    // Both damaged: no set, and everything else as before.
    for (const auto* name : kProtectedFiles) WriteFile(fixture.cache() / name, "not a protected set");
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedArtifacts == 0);
        CHECK(Run(store, fixture, Numbered(4)).outcome == ShaderStoreOutcome::Hit);
    });
}

// A build without protected sets reads and writes the index and the packs alone, as these stores do with the files moved away.
void TestProtectedSetAndTheFormatBeforeIt() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 8);
    // Such a build's store: no set, and every variant is a hit.
    for (const auto* name : kProtectedFiles) CHECK(!fs::exists(fixture.cache() / name));
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedArtifacts == 0);
        CHECK(store.IndexInfo().artifacts == 8);
        CHECK(RunNumbered(store, fixture, 0, 8) == 0);
        CHECK(store.Stats().hits == 8);
        Protect(store, fixture, 0, 4);
    });
    const auto away = fixture.folder / "away";
    fs::rename(fixture.cache() / kProtectedFiles[0], away);
    // Its start under a tight limit evicts protected artifacts too, and compaction moves the ones it keeps.
    Boot(TightOptions(fixture, 5000), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().artifactsEvicted == 3);
        CHECK(store.IndexInfo().packsCompacted > 0);
        CHECK(Run(store, fixture, Numbered(7)).outcome == ShaderStoreOutcome::Hit);
    });
    fs::rename(away, fixture.cache() / kProtectedFiles[0]);
    const auto held = Held(fixture, keys);
    const auto lost = static_cast<uint64_t>(std::count(held.begin(), held.begin() + 4, '0'));
    CHECK(lost > 0 && lost < 4);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedArtifacts == 4 - lost);
        CHECK(store.IndexInfo().protectedMissing == lost);
        // Rebuilt on request, and protected again without a new commit.
        CHECK(RunNumbered(store, fixture, 0, 4) == static_cast<int>(lost));
        CHECK(store.IndexInfo().protectedMissing == 0);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "11110000");
}

void TestProtectedSetCollectsFromManyThreads() {
    Fixture fixture;
    constexpr int kCount = 64, kProtectedCount = 48;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), kCount / 2);  // The other half compiles below.
    WriteNumbered(fixture, kCount);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        std::atomic<int> next{}, second{};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&] {
                if (store.BeginProtectedSet()) ++second;
                for (int i = next++; i < kProtectedCount * 3; i = next++) Run(store, fixture, Numbered(i % kProtectedCount));
            });
        }
        for (auto& thread : threads) thread.join();
        CHECK(second == 0);  // One collection at a time, and a refused Begin does not disturb it.
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
        CHECK(store.IndexInfo().protectedArtifacts == kProtectedCount);
        RunNumbered(store, fixture, kProtectedCount, kCount);
        CHECK(store.IndexInfo().protectedArtifacts == kProtectedCount);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().artifacts == kProtectedCount);
        CHECK(RunNumbered(store, fixture, 0, kProtectedCount) == 0);
    });
}

void TestWhatAProtectedSetCollects() {
    Fixture fixture;
    WriteBasicShaders(fixture);
    WriteNumbered(fixture, 2);
    WriteFile(fixture.shaders() / "Bad.hlsl", "compile_error\n");
    WriteFile(fixture.shaders() / "Broken.hlsl", "#error no\n");
    std::vector<ShaderStoreHash> keys;
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        // Before Begin: not collected.
        keys.push_back(Run(store, fixture, Numbered(0)).compileKey);
        CHECK(store.BeginProtectedSet());
        // Failures give nothing to protect, and do not stop the set.
        CHECK(Run(store, fixture, Variant{ "Bad.hlsl" }).outcome == ShaderStoreOutcome::Failed);
        CHECK(Run(store, fixture, Variant{ "Broken.hlsl" }).outcome == ShaderStoreOutcome::Failed);
        CHECK(Run(store, fixture, Numbered(1), {}, nullptr, true).outcome == ShaderStoreOutcome::Failed);
        // Two variants that share an artifact.
        const auto first = Run(store, fixture, Variant{ "Root.hlsl", "A=1" });
        const auto second = Run(store, fixture, Variant{ "Root.hlsl", "A=2" });
        CHECK(second.outcome == ShaderStoreOutcome::Absorbed && first.compileKey == second.compileKey);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
        CHECK(store.IndexInfo().protectedArtifacts == 1);
        keys.push_back(first.compileKey);
        // A hot reload while collecting: the variant's last artifact counts.
        CHECK(store.BeginProtectedSet());
        Run(store, fixture);
        WriteFile(fixture.shaders() / "Common.hlsli", "edited code\n");
        store.BeginGeneration();
        const auto edited = Run(store, fixture);
        CHECK(edited.outcome == ShaderStoreOutcome::Compiled);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
        CHECK(store.IndexInfo().protectedArtifacts == 1);
        keys.push_back(edited.compileKey);
        // Nothing but failures: not a set.
        CHECK(store.BeginProtectedSet());
        Run(store, fixture, Variant{ "Bad.hlsl" });
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Empty);
        CHECK(store.IndexInfo().protectedArtifacts == 1);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "001");
}

void TestMissingProtectedArtifacts() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 4);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 2);
        // An artifact lost before the commit: the store cannot keep what the host states, so the old set stays.
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 2, 4);
        store.RemoveArtifact(keys[3]);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::ArtifactMissing);
        CHECK(store.IndexInfo().protectedArtifacts == 2);
        // One lost after it: still in the set, and protected again once it is rebuilt.
        store.RemoveArtifact(keys[1]);
        CHECK(store.IndexInfo().protectedMissing == 1);
    });
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedMissing == 1);
        CHECK(Run(store, fixture, Numbered(1)).outcome == ShaderStoreOutcome::Compiled);
        CHECK(store.IndexInfo().protectedMissing == 0);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "1100");
    // A damaged record: found by the request that reads it, rebuilt, and still protected.
    const auto pack = PackFiles(fixture.cache()).front();
    auto bytes = ReadFile(pack);
    bytes[16 + 48 + 10] ^= 1;  // Past the pack's and the first record's headers.
    WriteFile(pack, bytes);
    Boot(TightOptions(fixture, 1), [&](ShaderStore& store) {
        CHECK(RunNumbered(store, fixture, 0, 2) == 1);
        CHECK(store.Stats().misses[static_cast<size_t>(ShaderStoreMiss::ArtifactInvalid)] == 1);
        CHECK(store.IndexInfo().protectedArtifacts == 2);
    });
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "1100");
}

void TestOnlyTheOwnerProtects() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 4);
    ShaderStore owner(TightOptions(fixture, kUnlimited));
    Protect(owner, fixture, 0, 2);
    const auto before = ReadFile(fixture.cache() / kProtectedFiles[0]);
    const auto refuses = [&](const ShaderStoreOptions& options) {
        ShaderStore store(options);
        CHECK(!store.BeginProtectedSet());
        RunNumbered(store, fixture, 2, 4);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::NotCollecting);
        return store.IndexInfo().protectedArtifacts;
    };
    auto readOnly = fixture.Options();
    readOnly.readOnly = true;
    CHECK(refuses(readOnly) == 2);  // It reads the set, for its report.
    auto notPersistent = fixture.Options();
    notPersistent.persistent = false;
    CHECK(refuses(notPersistent) == 0);
#if defined(_WIN32)
    CHECK(refuses(fixture.Options()) == 2);  // Another process's store.
#endif
    CHECK(ReadFile(fixture.cache() / kProtectedFiles[0]) == before);
    CHECK(!fs::exists(fixture.cache() / kProtectedFiles[1]));
}

void TestProtectedSetWriteFailure() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 4);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 2);
        // A folder where the next slot goes, so the write fails.
        fs::create_directories(fixture.cache() / kProtectedFiles[1]);
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 2, 4);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::WriteFailed);
        CHECK(store.IndexInfo().protectedArtifacts == 2);
    });
    // The same when the set's file could be written but the index could not.
    std::error_code ec;
    fs::remove(fixture.cache() / kProtectedFiles[1], ec);
    const IndexCopy index(fixture.cache());
    for (const auto* name : { "index.a", "index.b" }) {
        fs::remove(fixture.cache() / name, ec);
        fs::create_directories(fixture.cache() / name);
    }
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 2, 4);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::WriteFailed);
    });
    CHECK(!fs::exists(fixture.cache() / kProtectedFiles[1]));
    for (const auto* name : { "index.a", "index.b" }) fs::remove(fixture.cache() / name, ec);
    index.Restore();
    Boot(TightOptions(fixture, 1), [&](ShaderStore&) {});
    CHECK(Held(fixture, keys) == "1100");
}

void TestClearAndTheProtectedSet() {
    Fixture fixture;
    const auto keys = BuildNumbered(fixture, TightOptions(fixture, kUnlimited), 4);
    Boot(TightOptions(fixture, kUnlimited), [&](ShaderStore& store) {
        Protect(store, fixture, 0, 2);
        store.ClearIndex();
    });
    // Without records nothing is referenced, and the set alone decides.
    Boot(TightOptions(fixture, 1), [&](ShaderStore& store) {
        CHECK(store.IndexInfo().protectedArtifacts == 2);
        CHECK(Run(store, fixture, Numbered(0)).outcome == ShaderStoreOutcome::Absorbed);
        CHECK(store.BeginProtectedSet());
        RunNumbered(store, fixture, 0, 2);
        store.Clear();
        for (const auto* name : kProtectedFiles) CHECK(!fs::exists(fixture.cache() / name));
        // The collection goes on, without what was cleared.
        RunNumbered(store, fixture, 3, 4);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
        CHECK(store.IndexInfo().protectedArtifacts == 1);
    });
    CHECK(Held(fixture, keys) == "0001");
}

// The newest index slot, read and written by the format's rules (schema 2) and not by the store's own code, so these tests also
// hold the format still for builds that read it.
struct SavedIndex {
#pragma pack(push, 1)
    struct Header { uint32_t magic, schema; uint64_t saveCount, payloadSize; ShaderStoreHash payloadHash; };
    struct File { uint32_t path; uint8_t exists; ShaderStoreHash hash; };
    struct Variant { ShaderStoreHash key, root, compileKey; uint32_t set; uint8_t status, format; uint32_t lastUsed; };
#pragma pack(pop)
    fs::path slot;
    Header header{};
    uint32_t startCount{};
    std::vector<std::string> paths;
    std::vector<File> files;
    std::vector<std::vector<uint32_t>> sets;
    std::vector<std::pair<Variant, std::string>> variants;
    std::string rest;  // packs and artifacts

    explicit SavedIndex(const fs::path& cache) {
        std::string data;
        for (const auto* name : { "index.a", "index.b" }) {
            const auto text = ReadFile(cache / name);
            Header found{};
            if (text.size() < sizeof(found)) continue;
            std::memcpy(&found, text.data(), sizeof(found));
            CHECK(found.magic == 0x58495353 && found.schema == 2 && found.payloadSize == text.size() - sizeof(found));
            CHECK(HashShaderText(std::string_view(text).substr(sizeof(found))) == found.payloadHash);
            if (!data.empty() && found.saveCount < header.saveCount) continue;
            header = found; data = text; slot = cache / name;
        }
        CHECK(!data.empty());
        size_t at = sizeof(header);
        const auto take = [&](auto& value) { CHECK(data.size() - at >= sizeof(value)); std::memcpy(&value, data.data() + at, sizeof(value)); at += sizeof(value); };
        const auto count = [&] { uint32_t value{}; take(value); return value; };
        const auto text = [&] { const auto size = count(); CHECK(data.size() - at >= size); at += size; return data.substr(at - size, size); };
        startCount = count();
        paths.resize(count());
        for (auto& path : paths) path = text();
        files.resize(count());
        for (auto& file : files) { take(file); CHECK(file.path < paths.size()); }
        sets.resize(count());
        for (auto& set : sets) {
            set.resize(count());
            for (auto& id : set) { take(id); CHECK(id < files.size()); }
            CHECK(std::is_sorted(set.begin(), set.end()));  // The store finds a set by its sorted ids.
        }
        variants.resize(count());
        for (auto& [variant, diagnostics] : variants) { take(variant); CHECK(variant.set < sets.size()); diagnostics = text(); }
        rest = data.substr(at);
    }

    void Write() {
        std::string payload;
        const auto put = [&](const auto& value) { payload.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
        const auto count = [&](size_t value) { put(static_cast<uint32_t>(value)); };
        put(startCount);
        count(paths.size());
        for (const auto& path : paths) { count(path.size()); payload += path; }
        count(files.size());
        for (const auto& file : files) put(file);
        count(sets.size());
        for (const auto& set : sets) { count(set.size()); for (const auto id : set) put(id); }
        count(variants.size());
        for (const auto& [variant, diagnostics] : variants) { put(variant); count(diagnostics.size()); payload += diagnostics; }
        payload += rest;
        header.payloadSize = payload.size();
        header.payloadHash = HashShaderText(payload);
        WriteFile(slot, std::string(reinterpret_cast<const char*>(&header), sizeof(header)) + payload);
    }

    // Every set is used by a variant, every file by a set and every path by a file.
    bool Compact() const {
        std::set<uint32_t> usedSets, usedFiles, usedPaths;
        for (const auto& [variant, diagnostics] : variants) usedSets.insert(variant.set);
        for (const auto& set : sets) usedFiles.insert(set.begin(), set.end());
        for (const auto& file : files) usedPaths.insert(file.path);
        return usedSets.size() == sets.size() && usedFiles.size() == files.size() && usedPaths.size() == paths.size();
    }

    // What a build that never dropped anything leaves: entries nothing uses, before and between the used ones.
    void AddUnused(uint32_t count) {
        paths.insert(paths.begin(), "shaders/removed.hlsli");
        for (auto& file : files) ++file.path;
        std::vector<File> old;
        for (uint32_t i = 0; i < count; ++i) old.push_back({ 0, 1, HashShaderText("old" + std::to_string(i)) });
        files.insert(files.begin(), old.begin(), old.end());
        for (auto& set : sets) for (auto& id : set) id += count;
        std::vector<std::vector<uint32_t>> grown;
        for (uint32_t i = 0; i < count; ++i) grown.push_back({ i });
        for (auto& set : sets) { grown.push_back(set); grown.push_back({ 0, set.empty() ? 1u : set.back() }); }
        for (auto& [variant, diagnostics] : variants) variant.set = count + variant.set * 2;
        sets = std::move(grown);
    }
};

// Four variants: two read their own include besides the shared one, one looks for a file that is not there, one fails.
const std::vector<Variant> kIndexed{ { "One.hlsl" }, { "Two.hlsl" }, { "Shadow.hlsl" }, { "Bad.hlsl" } };

void WriteIndexed(const Fixture& fixture) {
    WriteFile(fixture.shaders() / "Shared.hlsli", "shared 0\n");
    WriteFile(fixture.shaders() / "OnlyOne.hlsli", "one 0\n");
    WriteFile(fixture.shaders() / "OnlyTwo.hlsli", "two 0\n");
    WriteFile(fixture.shaders() / "One.hlsl", "#include \"Shared.hlsli\"\n#include \"OnlyOne.hlsli\"\nroot one\n");
    WriteFile(fixture.shaders() / "Two.hlsl", "#include \"Shared.hlsli\"\n#include \"OnlyTwo.hlsli\"\nroot two\n");
    WriteFile(fixture.shaders() / "Shadow.hlsl", "#include \"Shared.hlsli\"\nroot shadow\n");
    WriteFile(fixture.shaders() / "Bad.hlsl", "#include \"Shared.hlsli\"\ncompile_error\n");
}

// The search folder before the shaders' own holds nothing, so each include records a file that does not exist.
std::vector<ShaderStoreResult> RunIndexed(ShaderStore& store, const Fixture& fixture) {
    std::vector<ShaderStoreResult> results;
    for (const auto& variant : kIndexed) results.push_back(Run(store, fixture, variant, { fixture.shaders() / "Local", fixture.shaders() }));
    return results;
}

// A new store answers every variant from its record: nothing is preprocessed or compiled.
void CheckIndexedIsWarm(const Fixture& fixture) {
    Boot(fixture, [&](ShaderStore& store) {
        const auto results = RunIndexed(store, fixture);
        for (size_t i = 0; i + 1 < results.size(); ++i) CHECK(results[i].outcome == ShaderStoreOutcome::Hit);
        CHECK(results.back().outcome == ShaderStoreOutcome::Failed && results.back().failureFromCache && results.back().diagnostics == "compile error");
        CHECK(g_preprocesses == 0 && g_compiles == 0);
        // The records still name their own files, by the renumbered ids.
        std::set<std::string> read;
        CHECK(store.ForEachDependency(VariantKeyOf(kIndexed[1]), [&](const fs::path& path) { read.insert(path.filename().string()); }));
        CHECK(read == (std::set<std::string>{ "shared.hlsli", "onlytwo.hlsli" }));
    });
}

// Each edit of a shared include gives every variant a new set. Only the last ones are saved.
void TestSavedIndexHoldsOnlyUsedSets() {
    Fixture fixture;
    WriteIndexed(fixture);
    Boot(fixture, [&](ShaderStore& store) {
        for (int edit = 0; edit < 20; ++edit) {
            WriteFile(fixture.shaders() / "Shared.hlsli", "shared " + std::to_string(edit) + "\n");
            if (edit % 4 == 0) WriteFile(fixture.shaders() / "OnlyOne.hlsli", "one " + std::to_string(edit) + "\n");
            store.BeginGeneration();
            RunIndexed(store, fixture);
            store.Flush();
        }
        CHECK(store.IndexInfo().dependencySets == 60);  // In memory they stay until the store closes.
    });
    const SavedIndex saved(fixture.cache());
    CHECK(saved.Compact());
    CHECK(saved.variants.size() == 4 && saved.sets.size() == 3 && saved.files.size() == 6 && saved.paths.size() == 6);
    CheckIndexedIsWarm(fixture);
    // A change is still found, and blamed on the right file.
    WriteFile(fixture.shaders() / "OnlyTwo.hlsli", "two changed\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto results = RunIndexed(store, fixture);
        CHECK(results[0].outcome == ShaderStoreOutcome::Hit && results[2].outcome == ShaderStoreOutcome::Hit);
        CHECK(results[1].outcome == ShaderStoreOutcome::Compiled && results[1].changedFile == "shaders/onlytwo.hlsli");
    });
    // So is a file that did not exist.
    WriteFile(fixture.shaders() / "Local" / "OnlyOne.hlsli", "local one\n");
    Boot(fixture, [&](ShaderStore& store) {
        const auto results = RunIndexed(store, fixture);
        CHECK(results[0].outcome == ShaderStoreOutcome::Compiled && results[0].changedFile == "shaders/local/onlyone.hlsli");
        CHECK(results[1].outcome == ShaderStoreOutcome::Hit);
    });
}

// An index that kept every set, as builds before this wrote it: read, answered from, and saved without them. Nothing a
// variant, an artifact or the protected set needs goes with them.
void TestIndexWithUnusedSetsShrinks() {
    Fixture fixture;
    WriteIndexed(fixture);
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(store.BeginProtectedSet());
        RunIndexed(store, fixture);
        CHECK(store.CommitProtectedSet(ShaderStoreProtect::Replace) == ShaderStoreProtectResult::Committed);
    });
    SavedIndex index(fixture.cache());
    const auto before = index;
    index.AddUnused(500);
    index.Write();
    CHECK(!SavedIndex(fixture.cache()).Compact());
    // A read-only store reads it and leaves it alone.
    auto readOnly = fixture.Options();
    readOnly.readOnly = true;
    Boot(readOnly, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().dependencySets == 506);
        CHECK(RunIndexed(store, fixture)[0].outcome == ShaderStoreOutcome::Hit);
    });
    CHECK(SavedIndex(fixture.cache()).sets.size() == 506);
    CheckIndexedIsWarm(fixture);
    const SavedIndex after(fixture.cache());
    CHECK(after.Compact());
    CHECK(after.sets == before.sets && after.paths == before.paths && after.files.size() == before.files.size());
    CHECK(after.variants.size() == before.variants.size());
    Boot(fixture, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.dependencySets == 3 && info.artifacts == 3 && info.protectedArtifacts == 3 && info.protectedMissing == 0);
    });
    CheckIndexedIsWarm(fixture);
}

// The save that shrinks the index is cut short, or cannot be written: the other slot still answers everything.
void TestShrinkingSaveCanFail() {
    for (const bool torn : { true, false }) {
        Fixture fixture;
        WriteIndexed(fixture);
        Boot(fixture, [&](ShaderStore& store) { RunIndexed(store, fixture); });
        SavedIndex index(fixture.cache());
        index.AddUnused(500);
        index.Write();
        const auto other = fixture.cache() / (index.slot.filename() == "index.a" ? "index.b" : "index.a");
        std::error_code ec;
        if (torn) {
            Boot(fixture, [&](ShaderStore& store) { RunIndexed(store, fixture); });
            CHECK(SavedIndex(fixture.cache()).slot == other);
            const auto text = ReadFile(other);
            WriteFile(other, text.substr(0, text.size() / 2));
        } else {
            fs::remove(other, ec);
            fs::create_directories(other / "blocks the write");
            Boot(fixture, [&](ShaderStore& store) {
                RunIndexed(store, fixture);
                store.Flush();
                CHECK(store.IndexInfo().savedBytes == 0);
            });
            fs::remove_all(other, ec);
        }
        CheckIndexedIsWarm(fixture);
        CHECK(SavedIndex(fixture.cache()).slot == other && SavedIndex(fixture.cache()).Compact());
        CheckIndexedIsWarm(fixture);
    }
}

// Saves run while other threads look up, build and record. Every state saved is whole, and so is the last.
void TestSavesDuringLookups() {
    Fixture fixture;
    constexpr int kVariants = 64;
    WriteFile(fixture.shaders() / "Shared.hlsli", "shared\n");
    for (int i = 0; i < kVariants; ++i) {
        WriteFile(fixture.shaders() / ("Own" + std::to_string(i) + ".hlsli"), "own 0\n");
        WriteFile(fixture.shaders() / ("V" + std::to_string(i) + ".hlsl"), "#include \"Shared.hlsli\"\n#include \"Own" + std::to_string(i) + ".hlsli\"\n" + std::to_string(i) + "\n");
    }
    const auto runAll = [&](ShaderStore& store) {
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < kVariants; ++i) {
                    const int which = (i + t * 8) % kVariants;
                    const auto result = Run(store, fixture, Variant{ "V" + std::to_string(which) + ".hlsl" });
                    CHECK(result.outcome != ShaderStoreOutcome::Failed);
                    CHECK(Text(result).find("\n" + std::to_string(which) + "\n") != std::string::npos);
                }
            });
        }
        for (auto& thread : threads) thread.join();
    };
    Boot(fixture, [&](ShaderStore& store) {
        runAll(store);
        std::atomic<bool> stop{};
        std::thread saver([&] {
            while (!stop) {
                store.Flush();
                CHECK(SavedIndex(fixture.cache()).Compact());
            }
        });
        for (int edit = 1; edit <= 10; ++edit) {
            for (int i = edit; i < kVariants; i += 3) WriteFile(fixture.shaders() / ("Own" + std::to_string(i) + ".hlsli"), "own " + std::to_string(edit) + "\n");
            store.BeginGeneration();
            runAll(store);
        }
        stop = true;
        saver.join();
    });
    Boot(fixture, [&](ShaderStore& store) {
        CHECK(store.IndexInfo().dependencySets == kVariants);
        runAll(store);
        CHECK(g_preprocesses == 0 && g_compiles == 0);
    });
}

// The startup cost of an index the size of the game's, about 7,000 artifacts. Printed, not checked.
void TestIndexLoadTimeAtGameSize() {
    Fixture fixture;
    WriteFile(fixture.shaders() / "Root.hlsl", "#include \"Common.hlsli\"\nUSE_DEFINES\n" + Noise(200, 11));
    WriteFile(fixture.shaders() / "Common.hlsli", "common\n");
    constexpr int kVariants = 7000;
    Boot(fixture, [&](ShaderStore& store) {
        for (int i = 0; i < kVariants; ++i) Run(store, fixture, Variant{ "Root.hlsl", "V" + std::to_string(i) });
    });
    Boot(fixture, [&](ShaderStore& store) {
        const auto info = store.IndexInfo();
        CHECK(info.variants == kVariants);
        CHECK(info.artifacts == kVariants);
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kVariants; ++i) CHECK(Run(store, fixture, Variant{ "Root.hlsl", "V" + std::to_string(i) }).outcome == ShaderStoreOutcome::Hit);
        const auto hits = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        std::printf("7000 variants: index load %llu us, pack open %llu us, evict and compact %llu us, %d hits in %lld us, index %llu KB\n",
            static_cast<unsigned long long>(info.indexLoadMicroseconds), static_cast<unsigned long long>(info.packScanMicroseconds),
            static_cast<unsigned long long>(info.compactMicroseconds), kVariants, static_cast<long long>(hits),
            static_cast<unsigned long long>(fs::file_size(fixture.cache() / "index.a") >> 10));
    });
}

}  // namespace

int main() {
    TestKeysSeparateFields();
    TestCanonicalText();
    TestSecondBootDoesNoWork();
    TestTouchedAndFutureTimesDoNoWork();
    TestLosingTheIndexNeverCompiles();
    TestCommentEditIsAbsorbedAndRevertCompilesNothing();
    TestChangesThatTimestampsMissAreDetected();
    TestOnlyDependentVariantsRebuild();
    TestFilesNeverOpenedDoNotCount();
    TestNewFileShadowingAnIncludeIsDetected();
    TestFlagsSeparateVariants();
    TestVariantsWithTheSameTextShareOneArtifact();
    TestDefinesThatChangeTextDoNotShare();
    TestCorruptArtifactCompilesAgain();
    TestCorruptIndexSlotFallsBack();
    TestRememberedCompileFailures();
    TestRememberedPreprocessFailures();
    TestTransientFailureIsNotRemembered();
    TestDebugBuildsDoNotAbsorbOrShare();
    TestGeneratedRootIsTrackedByItsBytes();
    TestFactsAreCheckedAtEachLookup();
    TestMovingTheFolderInvalidatesNothing();
    TestHotReloadSeesEditsInTheNextGeneration();
    TestForEachDependencyWorksAfterHits();
    TestDependencySetsAreShared();
    TestEvictionKeepsWhatIsInUse();
    TestNotPersistentTouchesNoDisk();
    TestSecondInstanceDoesNotSaveTheIndex();
    TestClearKeepsOrDropsArtifacts();
    TestSavedArtifactOutlivesTheStore();
    TestConcurrentRequestsCompileOnce();
    TestSaverRunsInTheBackground();
    TestRememberedDiagnosticsAreCapped();
    TestStartupReportsWhatItFound();
    TestEachFileIsReadOncePerGeneration();
    TestRemoveArtifactRebuildsOnce();
    TestGenerationMoves();
    TestSummaryNamesTheCause();
    TestPathsOutsideTheRootStillWork();
    TestNonAsciiPaths();
    TestEmptyIncludeIsNotMissing();
    TestArtifactsRoundTripCompressed();
    TestPacksRollOver();
    TestKilledProcessKeepsItsAppends();
    TestConcurrentWritersAppend();
    TestCompactionReclaimsSpace();
    TestEvictionCompactsThePacks();
    TestShippedStoreIsReadFirst();
    TestShippedStoreChecksFacts();
    TestProtectedSetMayUseShippedArtifacts();
    TestReadOnlyStoreWritesNothing();
    TestProtectedSetSurvivesALimitBelowItsSize();
    TestTheLimitCountsUnprotectedBytesOnly();
    TestAbandonedProtectedSetChangesNothing();
    TestNewProtectedSetReleasesTheOld();
    TestDamagedProtectedSetFallsBack();
    TestProtectedSetAndTheFormatBeforeIt();
    TestProtectedSetCollectsFromManyThreads();
    TestWhatAProtectedSetCollects();
    TestMissingProtectedArtifacts();
    TestOnlyTheOwnerProtects();
    TestProtectedSetWriteFailure();
    TestClearAndTheProtectedSet();
    TestSavedIndexHoldsOnlyUsedSets();
    TestIndexWithUnusedSetsShrinks();
    TestShrinkingSaveCanFail();
    TestSavesDuringLookups();
    TestIndexLoadTimeAtGameSize();
    std::puts("ShaderStore tests passed");
    return 0;
}
