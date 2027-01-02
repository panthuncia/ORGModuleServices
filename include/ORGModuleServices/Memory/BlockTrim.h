#pragma once

#include <ORGModuleServices/Memory/BudgetTarget.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>

namespace org::services::memory {

/**
 * @brief Gives OpenRenderGraph's allocator's empty blocks back to the driver when the process is over its video memory target.
 *
 * The allocator frees a block that empties only when a second one is already empty, or when the budget is exceeded at that
 * moment. Each pool keeps one empty block in reserve, and nothing looks at the empty blocks again when the budget falls later
 * (another application takes video memory while the host runs in the background). Once a second, at once when the host's
 * window gets the focus back, and every frame while somebody waits for memory (BudgetTarget::Want), this reads the budget
 * again; while use is over the target (BudgetTarget), or system memory is at 90%
 * of its own budget, it frees every empty block of that kind, the reserve blocks included, and the range pool's kept pages. An
 * empty block holds no allocation, so nothing the GPU uses goes. Nothing moves: free space inside blocks that still hold
 * allocations is the mover's (org::relocation::Mover).
 *
 * A host can also ask for the reserve blocks to go once they stay empty (SetReleaseIdleAfter), whatever the use. Then a loading
 * peak's blocks don't stay until memory is short.
 *
 * Each check also sets what the allocator's spillable allocations leave free (BudgetTarget::Reserve).
 *
 * Logs what it frees and each crossing of the target through spdlog.
 */
class BlockTrim {
public:
    struct Hooks {
        /**
         * @brief Called at a budget check that finds use past the limit while memory waits in the deferred free queue
         * (BudgetTarget::PendingFrees): the host should free it all now.
         */
        std::function<void()> drainPendingFrees;
    };

    BlockTrim(BudgetTarget& a_target, Hooks a_hooks = {}) : m_target(a_target), m_hooks(std::move(a_hooks)) {}

    /** @brief The frame's end, while the graph's device memory is live. One thread calls it. */
    void AtFrameEnd();

    /**
     * @brief Frees the empty blocks of video memory also under the target, once some have been empty at every check for this long. 0, the
     * default, keeps them. The next allocation that finds no room pays for a new block, so a_time should be longer than the pauses
     * between bursts. The thread that calls AtFrameEnd calls it.
     */
    void SetReleaseIdleAfter(std::chrono::seconds a_time) { m_idleAfter = a_time; }

    /** @brief The host's window got the focus (true) or lost it. The next AtFrameEnd checks the budget at once. Any thread. */
    void NotifyFocus(bool a_focused);

    /**
     * @brief For tests: caps the video memory budget at a_mib MiB (0 removes the cap), for the target and, when a_deviceLive, for the
     * allocator, which places allocations in system memory past it. Checked at the next frame's end. Any thread.
     */
    void SetTestBudgetLimit(std::uint64_t a_mib, bool a_deviceLive);

    /** @brief Logs the allocator's blocks per segment group: used, free, empty and the largest free range. Any thread. */
    static void LogCensus(const char* a_why);

private:
    BudgetTarget& m_target;
    Hooks m_hooks;
    // Why the next frame's end checks at once: 1 the focus came back, 2 a test changed the budget.
    std::atomic<int> m_checkNow{ 0 };
    std::chrono::steady_clock::time_point m_next{};
    std::chrono::seconds m_idleAfter{ 0 };
    std::chrono::steady_clock::time_point m_emptySince{};  // when a check first found empty blocks; zero while there are none
};

}  // namespace org::services::memory
