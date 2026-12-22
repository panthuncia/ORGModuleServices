// ORGShaderLocalArrays <store folder> [--limit <bytes>] [--list <count>]
//
// Reports the local arrays of every DXIL stage a shader store holds (org::services::ShaderStore: the folder with index.a and
// packs), and names the compute shaders above the limit (kComputeLocalArrayWarningBytes by default). For shaders built before
// ComputeLocalArrayWarning existed, which a compile checks from now on. The store is opened read-only and never changed.
//
// A stage is found by its container inside the artifact, so a host's own artifact layout does not matter. A library's number is
// its largest function's, since its entries run apart. SPIR-V is counted, not measured.
// Exit code: 0 nothing above the limit, 1 something is, 2 the store or the compiler could not be used.
#include <ORGModuleServices/ShaderReflection.h>
#include <ORGModuleServices/ShaderStore.h>

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace org::services;
using Bytes = std::span<const std::byte>;

struct Stage {
    ShaderStoreHash artifact;
    uint32_t kind = 0;
    DxilLocalArrays arrays;
};

uint32_t Word(Bytes bytes, size_t offset) {
    uint32_t value = 0;
    if (offset <= bytes.size() && bytes.size() - offset >= sizeof(value)) std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

// The next DXIL container at or after position, or nothing. Its header holds its size at 24.
Bytes NextContainer(Bytes artifact, size_t& position) {
    const std::string_view text(reinterpret_cast<const char*>(artifact.data()), artifact.size());
    while ((position = text.find("DXBC", position)) != std::string_view::npos) {
        const auto rest = artifact.subspan(position);
        if (const size_t size = Word(rest, 24); size >= 32 && size <= rest.size()) {
            position += size;
            return rest.first(size);
        }
        ++position;
    }
    return {};
}

// The stage in the program's version word (DXIL's shader kinds), or ~0 when the container has no DXIL.
uint32_t Kind(Bytes container) {
    for (uint32_t part = 0; part < Word(container, 28) && part < 64; ++part) {
        const size_t offset = Word(container, 32 + size_t{ 4 } * part);
        if (Word(container, offset) == 0x4C495844) return Word(container, offset + 8) >> 16;
    }
    return ~0u;
}

std::string KindName(uint32_t kind) {
    static constexpr const char* kNames[] = { "pixel", "vertex", "geometry", "hull", "domain", "compute", "library", "raygen", "intersection", "any hit",
        "closest hit", "miss", "callable", "mesh", "amplification" };
    return kind < std::size(kNames) ? kNames[kind] : "stage " + std::to_string(kind);
}
constexpr uint32_t kCompute = 5, kLibrary = 6;

uint64_t Needed(const Stage& stage) { return stage.kind == kLibrary ? stage.arrays.largestBytes : stage.arrays.bytes; }

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path folder;
    uint64_t limit = kComputeLocalArrayWarningBytes;
    size_t list = 5;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument == "--limit" && i + 1 < argc) limit = std::strtoull(argv[++i], nullptr, 10);
        else if (argument == "--list" && i + 1 < argc) list = std::strtoull(argv[++i], nullptr, 10);
        else if (folder.empty() && !argument.starts_with("--")) folder = argument;
        else { folder.clear(); break; }
    }
    if (folder.empty() || !std::filesystem::exists(folder / "packs")) {
        std::fprintf(stderr, "usage: ORGShaderLocalArrays <store folder> [--limit <bytes>] [--list <count>]\n");
        return 2;
    }
    if (!LoadLibraryW(L"dxcompiler.dll")) {
        std::fprintf(stderr, "dxcompiler.dll not found: put its folder on PATH\n");
        return 2;
    }
    ShaderStoreOptions options;
    options.sourceRoot = folder;
    options.cacheDirectory = folder;
    options.readOnly = true;
    const ShaderStore store(options);

    std::mutex mutex;
    std::vector<Stage> stages;
    std::atomic<size_t> unread{}, other{}, artifacts{};
    std::atomic<uint64_t> microseconds{};
    std::vector<std::pair<ShaderStoreHash, std::vector<std::byte>>> batch;
    const auto measure = [&] {
        std::atomic<size_t> next{};
        std::vector<std::thread> threads;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); ++t) {
            threads.emplace_back([&] {
                for (size_t i; (i = next.fetch_add(1)) < batch.size();) {
                    const auto& [key, artifact] = batch[i];
                    size_t position = 0, found = 0;
                    for (Bytes container; !(container = NextContainer(artifact, position)).empty();) {
                        const auto kind = Kind(container);
                        if (kind == ~0u) continue;
                        ++found;
                        const auto start = std::chrono::steady_clock::now();
                        const auto arrays = MeasureDxilLocalArrays(container);
                        microseconds += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
                        if (!arrays) { ++unread; continue; }
                        const std::scoped_lock lock(mutex);
                        stages.push_back({ key, kind, *arrays });
                    }
                    if (!found) ++other;
                }
            });
        }
        for (auto& thread : threads) thread.join();
        batch.clear();
    };
    size_t batchBytes = 0;
    store.ForEachArtifact([&](const ShaderStoreHash& key, uint8_t, Bytes artifact) {
        ++artifacts;
        batch.emplace_back(key, std::vector<std::byte>(artifact.begin(), artifact.end()));
        batchBytes += artifact.size();
        if (batchBytes < (size_t{ 512 } << 20)) return;
        measure();
        batchBytes = 0;
    });
    measure();

    std::sort(stages.begin(), stages.end(), [](const Stage& a, const Stage& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        if (Needed(a) != Needed(b)) return Needed(a) > Needed(b);
        return a.artifact.ToHex() < b.artifact.ToHex();
    });
    std::printf("%zu artifacts, %zu DXIL stages measured in %.1f ms each on average, %zu unreadable, %zu artifacts without DXIL. Limit %llu bytes.\n",
        artifacts.load(), stages.size(), stages.empty() ? 0.0 : microseconds / 1000.0 / stages.size(), unread.load(), other.load(),
        static_cast<unsigned long long>(limit));
    size_t computeAbove = 0;
    for (size_t first = 0; first < stages.size();) {
        const uint32_t kind = stages[first].kind;
        size_t end = first, above = 0;
        std::map<std::string, size_t> listed;  // Variants of one entry, by its largest.
        for (; end < stages.size() && stages[end].kind == kind; ++end) above += Needed(stages[end]) > limit;
        if (kind == kCompute) computeAbove = above;
        std::printf("%s: %zu stages, largest %llu bytes, %zu above the limit\n", KindName(kind).c_str(), end - first,
            static_cast<unsigned long long>(Needed(stages[first])), above);
        for (size_t i = first; i < end; ++i) {
            const auto& stage = stages[i];
            const bool over = kind == kCompute && Needed(stage) > limit;
            if (!over && (listed.size() >= list || Needed(stage) == 0)) break;
            // Every compute shader above the limit, and the largest of each other entry.
            if (++listed[stage.arrays.largestFunction] > 1 && !over) continue;
            std::printf("  %s%6llu bytes  %-60s artifact %s\n", over ? "OVER " : "", static_cast<unsigned long long>(Needed(stage)),
                stage.arrays.largestFunction.c_str(), stage.artifact.ToHex().c_str());
        }
        first = end;
    }
    if (unread) return 2;
    return computeAbove ? 1 : 0;
}
