#include <ORGModuleServices/Memory/BlockTrim.h>

#include <OpenRenderGraph/DeviceMemory.h>
#include <Resources/RangePool.h>

#include <spdlog/spdlog.h>

#include <format>
#include <string>

namespace org::services::memory {

namespace {

constexpr double kMiB = 1024.0 * 1024.0;
// System memory has no target: its empty blocks go at this share of its budget.
constexpr double kNearSystemBudget = 0.90;
constexpr auto kInterval = std::chrono::seconds(1);
constexpr int kWhyIdle = 3;  // the blocks stayed empty (SetReleaseIdleAfter)

const char* GroupName(rhi::MemorySegmentGroup a_group) {
    return a_group == rhi::MemorySegmentGroup::Local ? "video memory" : "system memory";
}

void TrimGroup(rhi::MemorySegmentGroup a_group, const rhi::ma::Budget& a_budget, int a_why) {
    const auto start = std::chrono::steady_clock::now();
    rhi::ma::ReleasedBlocks released{};
    if (!org::memory::ReleaseEmptyBlocks(a_group, released) || !released.blocks) {
        return;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    spdlog::info("[VRAM] freed {} empty allocator blocks ({:.1f} MB) of {} in {:.2f} ms: use {:.0f} of a {:.0f} MB budget{}", released.blocks,
        static_cast<double>(released.bytes) / kMiB, GroupName(a_group), ms, static_cast<double>(a_budget.usageBytes) / kMiB,
        static_cast<double>(a_budget.budgetBytes) / kMiB,
        a_why == 1 ? ", focus regained" : a_why == 2 ? ", budget changed" :
        a_why == kWhyIdle ? ", they stayed empty" :
                                                       "");
}

}  // namespace

void BlockTrim::AtFrameEnd() {
    const auto now = std::chrono::steady_clock::now();
    const int why = m_checkNow.exchange(0, std::memory_order_acq_rel);
    if (!why && now < m_next && !m_target.Wanted()) {
        return;
    }
    m_next = now + kInterval;
    // The allocator reuses its last budget fetch until it has made 30 allocations or frees; the budget can change without any.
    org::memory::RefreshBudget();
    rhi::ma::Budget local{}, system{};
    if (!org::memory::AllocatorBudget(local, system)) {
        return;
    }
    org::memory::SetLocalReserve(m_target.Reserve(local.budgetBytes));
    // Memory waiting in the deferred free queue is still counted by the driver. It goes soon, so it does not make use over the
    // target; but when it alone pushes use past the limit, the host frees it all.
    const std::uint64_t pending = m_target.PendingFrees();
    if (m_hooks.drainPendingFrees && pending && local.usageBytes > m_target.Limit(local.budgetBytes)) {
        m_hooks.drainPendingFrees();
    }
    const bool was = m_target.Over();
    const bool over = m_target.Follow(local.usageBytes > pending ? local.usageBytes - pending : 0, local.budgetBytes);
    if (over != was) {
        spdlog::info("[VRAM] video memory use is {}: {:.0f} MB, target {:.0f} of a {:.0f} MB budget", over ? "over the target" : "back under the target",
            static_cast<double>(local.usageBytes) / kMiB, static_cast<double>(m_target.Limit(local.budgetBytes)) / kMiB,
            static_cast<double>(m_target.Budget(local.budgetBytes)) / kMiB);
    }
    if (over) {
        // The range pool's emptied pages kept for its next ones go too.
        if (auto* pool = org::RangePool::Active()) {
            pool->ReleaseKeptPages();
        }
        TrimGroup(rhi::MemorySegmentGroup::Local, local, why);
        m_emptySince = {};
    } else if (m_idleAfter.count() > 0) {
        rhi::ma::BlockCensus census[2]{};
        const bool empty = org::memory::BlockCensus(census) && census[static_cast<std::size_t>(rhi::MemorySegmentGroup::Local)].emptyBlocks;
        if (!empty) {
            m_emptySince = {};
        } else if (m_emptySince == std::chrono::steady_clock::time_point{}) {
            m_emptySince = now;
        } else if (now - m_emptySince >= m_idleAfter) {
            TrimGroup(rhi::MemorySegmentGroup::Local, local, kWhyIdle);
            m_emptySince = {};
        }
    }
    if (system.budgetBytes && static_cast<double>(system.usageBytes) >= kNearSystemBudget * static_cast<double>(system.budgetBytes)) {
        TrimGroup(rhi::MemorySegmentGroup::NonLocal, system, why);
    }
}

void BlockTrim::NotifyFocus(bool a_focused) {
    if (a_focused) {
        m_checkNow.store(1, std::memory_order_release);
    }
}

void BlockTrim::SetTestBudgetLimit(std::uint64_t a_mib, bool a_deviceLive) {
    m_target.SetTestBudget(a_mib);
    if (a_deviceLive) {
        org::memory::SetBudgetLimit(rhi::MemorySegmentGroup::Local, a_mib << 20);
    }
    m_checkNow.store(2, std::memory_order_release);
    spdlog::info("[VRAM] test: the video memory budget {}", a_mib ? std::format("capped at {} MiB", a_mib) : std::string("uncapped"));
}

void BlockTrim::LogCensus(const char* a_why) {
    rhi::ma::BlockCensus census[2]{};
    if (!org::memory::BlockCensus(census)) {
        return;
    }
    for (const auto group : { rhi::MemorySegmentGroup::Local, rhi::MemorySegmentGroup::NonLocal }) {
        const auto& c = census[static_cast<std::size_t>(group)];
        const std::uint64_t free = c.blockBytes - c.usedBytes;
        spdlog::info(
            "[VRAM] allocator blocks ({}), {}: {} blocks {:.1f} MB, used {:.1f} MB, free {:.1f} MB ({:.1f}%), empty {} blocks {:.1f} MB, "
            "free in used blocks {:.1f} MB, largest free range {:.1f} MB",
            a_why, GroupName(group), c.blocks, static_cast<double>(c.blockBytes) / kMiB, static_cast<double>(c.usedBytes) / kMiB,
            static_cast<double>(free) / kMiB, c.blockBytes ? 100.0 * static_cast<double>(free) / static_cast<double>(c.blockBytes) : 0.0, c.emptyBlocks,
            static_cast<double>(c.emptyBytes) / kMiB, static_cast<double>(free - c.emptyBytes) / kMiB, static_cast<double>(c.largestFreeRange) / kMiB);
    }
}

}  // namespace org::services::memory
