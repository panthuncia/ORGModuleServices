#include <ORGModuleServices/PipelineRegistry.h>
#include <ORGModuleServices/PipelinePins.h>
#include <Render/PreparedPass.h>
#include <Render/RecordingTags.h>
#include <ORGModuleServices/CompileFlightRegistry.h>
#include <ORGModuleServices/Passes/GenerateMipsPass.h>
#include <ORGModuleServices/Passes/HzbPass.h>
#include <ORGModuleServices/Passes/PrefixSumPass.h>
#include <ORGModuleServices/Passes/SortScatter.h>
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#include <ORGModuleServices/ShaderCompiler.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>

#define CHECK(expression) do { if (!(expression)) return __LINE__; } while (false)

int main() {
	org::services::CompileFlightRegistry<int> flights;
	CHECK(flights.TryBecomeOwnerOrWait(1)); CHECK(flights.ActiveCount() == 1); flights.Complete(1);
    // A build reaches done with its payload, and a refused one with an error.
    std::atomic_uint32_t builds{};
    bool built{}, refused{};
    org::services::BuildPipeline([](org::services::ServiceTask task) { task(); return true; },
        [&] { ++builds; return std::static_pointer_cast<void>(std::make_shared<uint32_t>(42)); },
        [&](org::services::LiveBuild build) { built = build.payload && build.error.empty(); });
    CHECK(built); CHECK(builds == 1);
    org::services::BuildPipeline([](org::services::ServiceTask) { return false; }, [&] { ++builds; return org::services::PipelinePayload{}; },
        [&](org::services::LiveBuild build) { refused = !build.payload && !build.error.empty(); });
    CHECK(refused); CHECK(builds == 1);
    // A recording binds the version at its graph's pin, and the newest without one.
    {
        org::services::PipelineRegistry registry;
        registry.Configure([](org::services::ServiceTask task) { task(); return true; });
        const auto first = std::static_pointer_cast<void>(std::make_shared<uint32_t>(1));
        const auto second = std::static_pointer_cast<void>(std::make_shared<uint32_t>(2));
        org::services::LivePipelineDesc desc;
        desc.id = "pinned";
        desc.sources = { "Pinned.hlsl" };
        desc.rebuild = [second](const org::services::LiveRebuildRequest&, org::services::LiveRebuildDone done) {
            done(org::services::LiveBuild{ second, 2, {} });
        };
        const auto slot = registry.Register(std::move(desc), first, 1, registry.SourcesGeneration());
        const auto oldPin = registry.Pin();
        registry.RequestReload({}, true);
        CHECK(registry.Service().published == 1);
        const auto newPin = registry.Pin();
        CHECK(newPin->generation > oldPin->generation);
        auto recording = org::RecordingContext::ForSkipQuestions(org::RunRef{});
        CHECK(org::services::VersionFor(*slot, recording)->payload == second);
        recording.SetTags(std::make_shared<const org::RecordingTags>(org::RecordingTags{}.With(org::services::PipelinePinTag(), oldPin)));
        CHECK(org::services::VersionFor(*slot, recording)->payload == first);
        recording.SetTags(std::make_shared<const org::RecordingTags>(org::RecordingTags{}.With(org::services::PipelinePinTag(), newPin)));
        CHECK(org::services::VersionFor(*slot, recording)->payload == second);
        // Another extension's tag does not read as a pin.
        static const org::RecordingTagKey other{ "other" };
        recording.SetTags(std::make_shared<const org::RecordingTags>(org::RecordingTags{}.With(other, oldPin)));
        CHECK(org::services::VersionFor(*slot, recording)->payload == second);
    }
    // Mip steps halve, round down and stop at 1; the group counts cover each destination.
    const auto steps = org::services::PlanGenerateMips(5, 3, 3);
    CHECK(steps.size() == 2);
    CHECK(steps[0].sourceWidth == 5 && steps[0].sourceHeight == 3 && steps[0].destinationWidth == 2 && steps[0].destinationHeight == 1);
    CHECK(steps[1].destinationWidth == 1 && steps[1].destinationHeight == 1);
    CHECK(org::services::PlanGenerateMips(4, 4, 1).empty());
    const auto groups = org::services::PlanGenerateMipsGroups(64, 32, 2, 6);
    CHECK(groups.size() == 1 && groups[0].x == 4 && groups[0].y == 2 && groups[0].z == 6);
    // Prefix sum blocks round up.
    CHECK(org::services::PrefixSumBlocks(1) == 1 && org::services::PrefixSumBlocks(1024) == 1 && org::services::PrefixSumBlocks(1025) == 2);
    // The scatter's defines: the rank bits, and the range words only with ranges.
    CHECK(org::services::SortScatterDefines({}).size() == 1);
    const auto scatter = org::services::SortScatterDefines({.rankBits = 20, .ranges = true, .rangeSlotWord = 120, .rangeKeyWord = 132, .rangeSlotValue = 1});
    CHECK(scatter.size() == 5 && scatter[0].second == L"20" && scatter[1].second == L"120" && scatter[2].second == L"132" &&
        scatter[3].second == L"1" && scatter[4].second == L"0");
    // The HZB's mip 0 is half the next power of two, down to one texel.
    const auto hzb = org::services::PlanHzbLayout(1920, 1080);
    CHECK(hzb.width == 1024 && hzb.height == 1024 && hzb.mips == 11);
    CHECK(org::services::HzbTextureDescription(hzb).imageDimensions.size() == 11);
    // A 2048 domain builds every level in one dispatch from the depth's valid texels.
    const auto one = org::services::PlanHzbDispatches(hzb, 1920, 1080, 1.0f);
    CHECK(one.size() == 1 && one[0].level == 0 && one[0].constants.fromDepth == 1 && one[0].constants.mips == 11);
    CHECK(one[0].constants.validSize[0] == 1920 && one[0].constants.validSize[1] == 1080 && one[0].constants.domainSize[0] == 2048);
    CHECK(one[0].groupsX == 32 && one[0].groupsY == 32 && one[0].constants.workGroups == 1024 && one[0].constants.farValue == 1.0f);
    // An 8192 domain splits: six levels from the depth, then the rest from level 5.
    const auto large = org::services::PlanHzbLayout(5000, 5000);
    CHECK(large.width == 4096 && large.mips == 13);
    const auto two = org::services::PlanHzbDispatches(large, 5000, 5000, 0.0f);
    CHECK(two.size() == 2 && two[0].constants.mips == 6 && two[1].level == 6 && two[1].constants.fromDepth == 0);
    CHECK(two[1].constants.domainSize[0] == 128 && two[1].constants.mips == 7 && two[1].groupsX == 2 && two[1].constants.farValue == 0.0f);
    CHECK(one[0].groupsZ == 1 && one[0].constants.firstStoredLevel == 0 && org::services::HzbDomain(hzb).width == 2048);
    // An array pyramid: a layer per face, one dispatch for every layer.
    const auto faces = org::services::PlanHzbArrayLayout(256, 256, 6, 512);
    CHECK(faces.array && faces.layers == 6 && faces.width == 128 && faces.mips == 8 && faces.firstStoredLevel == 0);
    const auto facesDesc = org::services::HzbTextureDescription(faces);
    CHECK(facesDesc.isArray && facesDesc.arraySize == 6 && facesDesc.imageDimensions.size() == 6 * 8);
    const auto facesBuild = org::services::PlanHzbDispatches(faces, 256, 256, 1.0f);
    CHECK(facesBuild.size() == 1 && facesBuild[0].groupsZ == 6 && facesBuild[0].groupsX == 4);
    // A capped base stores the chain from the level that fits, and covers the same domain.
    const auto capped = org::services::PlanHzbArrayLayout(2048, 1024, 2, 256);
    CHECK(capped.width == 256 && capped.height == 128 && capped.firstStoredLevel == 2 && capped.mips == 9);
    CHECK(org::services::HzbDomain(capped).width == 2048 && org::services::HzbDomain(capped).height == 1024);
    const auto cappedBuild = org::services::PlanHzbDispatches(capped, 2048, 1024, 1.0f);
    CHECK(cappedBuild.size() == 1 && cappedBuild[0].constants.mips == 11 && cappedBuild[0].constants.firstStoredLevel == 2);
    // The cap leaves level 5 stored, since SPD's last group reads it back.
    const auto deep = org::services::PlanHzbArrayLayout(8192, 8192, 1, 16);
    CHECK(deep.firstStoredLevel == org::services::kHzbMaxUnstoredLevels && deep.width == 128);
    const auto deepBuild = org::services::PlanHzbDispatches(deep, 8192, 8192, 1.0f);
    CHECK(deepBuild.size() == 2 && deepBuild[0].constants.mips == 6 && deepBuild[1].level == 6 && deepBuild[1].constants.firstStoredLevel == 0);
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
    constexpr char shader[] = "[numthreads(1,1,1)] void main() {}";
    org::services::ShaderCompileRequest request{};
    request.sourceName = "inline-test.hlsl";
    request.source = { reinterpret_cast<const std::byte*>(shader), std::strlen(shader) };
    request.entryPoint = L"main"; request.target = L"cs_6_0";
    org::services::ShaderCompiler compiler;
    compiler.Configure([](org::services::ServiceTask task) { task(); return true; });
    const auto keyA = compiler.BuildKey(request), keyB = compiler.BuildKey(request);
    CHECK(keyA != 0 && keyA == keyB);
    if (compiler.Available()) { auto artifact = compiler.Compile(request); if (!artifact) std::fprintf(stderr, "%s\n", artifact.diagnostics.c_str()); CHECK(artifact); }
    if (compiler.Available()) {
        // The inspector sees each result once: the compile, not the memory-cache hit after it. It may compile a changed request.
        org::services::ShaderCompiler inspected;
        int plain = 0, debug = 0, wrong = 0;
        inspected.Inspect([&](const org::services::ShaderCompileRequest& seen, const org::services::ShaderArtifact& artifact) {
            wrong += !artifact || seen.transform;
            ++(seen.debugInfo ? debug : plain);
            if (seen.debugInfo) return;
            auto again = seen; again.debugInfo = true;
            wrong += !inspected.CompileHere(std::move(again));
        });
        CHECK(inspected.CompileHere(request)); CHECK(inspected.CompileHere(request));
        CHECK(plain == 1 && debug == 1 && wrong == 0);
    }
#endif
}
