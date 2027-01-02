// BlockTrim with both of its reasons at once: blocks that stayed empty (SetReleaseIdleAfter), and somebody who waits for memory
// (BudgetTarget::Want). CPU only: the allocator is made up here, behind the functions of OpenRenderGraph that BlockTrim calls.

#include <ORGModuleServices/Memory/BlockTrim.h>

#include <OpenRenderGraph/DeviceMemory.h>
#include <Resources/RangePool.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

constexpr std::uint64_t kMiB = 1ull << 20;
constexpr std::uint64_t kBudget = 8000 * kMiB;

// Video memory: one block in use, and empty ones of 64 MiB.
struct Allocator {
    std::uint64_t usedBytes = 0;
    std::uint32_t empty = 0;
    std::uint32_t releases = 0;  // that freed any
    std::uint32_t refreshes = 0;
    std::uint64_t reserve = 0;
    std::uint64_t Usage() const { return usedBytes + empty * 64 * kMiB; }
} g_video;

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what);
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

}  // namespace

namespace org::memory {
void RefreshBudget() noexcept { ++g_video.refreshes; }
bool AllocatorBudget(rhi::ma::Budget& local, rhi::ma::Budget& nonLocal) noexcept {
    local.usageBytes = g_video.Usage();
    local.budgetBytes = kBudget;
    nonLocal = {};
    return true;
}
void SetBudgetLimit(rhi::MemorySegmentGroup, std::uint64_t) noexcept {}
void SetLocalReserve(std::uint64_t bytes) noexcept { g_video.reserve = bytes; }
bool BlockCensus(rhi::ma::BlockCensus census[2]) noexcept {
    census[0] = census[1] = {};
    census[static_cast<std::size_t>(rhi::MemorySegmentGroup::Local)].emptyBlocks = g_video.empty;
    return true;
}
bool ReleaseEmptyBlocks(rhi::MemorySegmentGroup group, rhi::ma::ReleasedBlocks& released) noexcept {
    released = {};
    if (group != rhi::MemorySegmentGroup::Local) return true;
    released = { g_video.empty, g_video.empty * 64 * kMiB };
    g_video.releases += g_video.empty != 0;
    g_video.empty = 0;
    return true;
}
}  // namespace org::memory

org::RangePool* org::RangePool::Active() noexcept { return nullptr; }

namespace {

using namespace std::chrono_literals;
namespace memory = org::services::memory;

// A check now, without the second that lies between two.
void CheckNow(memory::BlockTrim& a_trim) {
    a_trim.NotifyFocus(true);
    a_trim.AtFrameEnd();
}

// Far under the target: only the time the blocks were empty counts, and only when asked for.
void IdleAlone() {
    g_video = { .usedBytes = 1000 * kMiB, .empty = 2 };
    memory::BudgetTarget target;
    memory::BlockTrim trim(target);
    CheckNow(trim);
    std::this_thread::sleep_for(1100ms);
    CheckNow(trim);
    CHECK(g_video.releases == 0);
    trim.SetReleaseIdleAfter(1s);
    CheckNow(trim);
    CHECK(g_video.releases == 0);
    std::this_thread::sleep_for(1100ms);
    CheckNow(trim);
    CHECK(g_video.releases == 1 && g_video.empty == 0);
    CHECK(g_video.reserve == target.Reserve(kBudget) && g_video.reserve != 0);
}

// Somebody waits while the idle time runs: the blocks go in the next frame, not after the time or the next second, and the idle time
// starts anew with the next empty blocks.
void WantDuringIdle() {
    g_video = { .usedBytes = 1000 * kMiB, .empty = 6 };
    memory::BudgetTarget target;
    memory::BlockTrim trim(target);
    trim.SetReleaseIdleAfter(1s);
    CheckNow(trim);
    const auto checks = g_video.refreshes;
    trim.AtFrameEnd();
    CHECK(g_video.refreshes == checks);  // not due
    CHECK(g_video.releases == 0);

    target.Want(static_cast<std::int64_t>(100 * kMiB), g_video.Usage());
    trim.AtFrameEnd();
    CHECK(target.Over());
    CHECK(g_video.releases == 1 && g_video.empty == 0);

    // More than enough came free, and the wait goes on: no longer over, and every frame still looks.
    trim.AtFrameEnd();
    CHECK(!target.Over());
    CHECK(g_video.refreshes == checks + 2);
    target.Want(-static_cast<std::int64_t>(100 * kMiB), 0);
    CHECK(target.Wanted() == 0);

    // The old time is over, but these blocks are new.
    std::this_thread::sleep_for(1100ms);
    g_video.empty = 1;
    CheckNow(trim);
    CHECK(g_video.releases == 1);
    std::this_thread::sleep_for(1100ms);
    CheckNow(trim);
    CHECK(g_video.releases == 2);
}

// While somebody waits without being over (enough is free, it has not been taken yet) the idle time still counts.
void IdleWhileWanted() {
    g_video = { .usedBytes = 1000 * kMiB };
    memory::BudgetTarget target;
    memory::BlockTrim trim(target);
    trim.SetReleaseIdleAfter(1s);
    target.Want(static_cast<std::int64_t>(100 * kMiB), 4000 * kMiB);
    g_video.empty = 1;
    trim.AtFrameEnd();
    trim.AtFrameEnd();
    CHECK(!target.Over() && g_video.releases == 0);
    std::this_thread::sleep_for(1100ms);
    trim.AtFrameEnd();
    CHECK(g_video.releases == 1);
}

}  // namespace

int main() {
    IdleAlone();
    WantDuringIdle();
    IdleWhileWanted();
    std::printf(failures ? "%d failures\n" : "block trim: ok\n", failures);
    return failures ? 1 : 0;
}
