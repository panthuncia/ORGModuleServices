#pragma once

#include <atomic>
#include <cstdint>

namespace org::services::memory {

/**
 * @brief A video memory target: how much of the driver's budget a process uses at most.
 *
 * Everything that frees video memory to stay within the budget (unloading content, lowering texture detail, giving the
 * allocator's empty blocks back, moving allocations out of sparse blocks) reads one target. With a target each, the one with the
 * lowest would do all the work, and windows that fill their room up to a higher share would be cut back for as long as the
 * process runs.
 *
 * Each acts once use is above Limit() and works towards Aim(), a little lower, so use that sits at the target does not start and
 * stop them. All members are safe from any thread unless noted.
 */
class BudgetTarget {
public:
    /** @brief The target before SetPercent is called. */
    static constexpr float kDefaultPercent = 80.0f;
    /** @brief The highest target. Beyond this share, what a frame allocates next no longer fits the budget. */
    static constexpr float kHighestPercent = 92.0f;
    /** @brief How far under the target Aim() is. */
    static constexpr float kMarginPercent = 2.0f;
    /** @brief Reserve(): one part in this many of the budget, at most kMostReserve. */
    static constexpr std::uint64_t kReserveShare = 8;
    static constexpr std::uint64_t kMostReserve = 384ull << 20;

    /** @brief a_testBudgetMiB caps the budget from the start, as SetTestBudget does; 0 leaves the driver's. */
    explicit BudgetTarget(std::uint64_t a_testBudgetMiB = 0) : m_testBudget(a_testBudgetMiB << 20) {}
    BudgetTarget(const BudgetTarget&) = delete;
    BudgetTarget& operator=(const BudgetTarget&) = delete;

    /** @brief Sets the target, in percent of the budget; at most kHighestPercent applies. */
    void SetPercent(float a_percent);
    float Percent() const;

    /** @brief The budget the target is a share of: the driver's, or a test's if that is smaller. 0 stays 0. */
    std::uint64_t Budget(std::uint64_t a_driverBudget) const;
    /**
     * @brief What content that can shrink leaves free of the budget, for what a frame can't do without. On a small card a few render
     * targets and staging buffers are a large share; on a big one the shares below leave more than this free anyway.
     */
    std::uint64_t Reserve(std::uint64_t a_driverBudget) const;
    /** @brief The most the process may use, in bytes, given the driver's budget. Lower while memory is wanted (Want). */
    std::uint64_t Limit(std::uint64_t a_driverBudget) const;
    /** @brief What over-target use is brought down to. */
    std::uint64_t Aim(std::uint64_t a_driverBudget) const;
    /** @brief kHighestPercent of the budget in bytes, or the budget without the reserve if that is less. Lower while memory is wanted. */
    std::uint64_t Highest(std::uint64_t a_driverBudget) const;

    /**
     * @brief For tests: a budget in MiB for every reader of the target, so a run that uses little memory reaches it. It only lowers
     * the driver's, and 0 removes it.
     */
    void SetTestBudget(std::uint64_t a_mib);

    /**
     * @brief Memory that one consumer is about to free, until it is measured. The others leave it out of the excess they act on,
     * or they would give up detail for an excess that is already being dealt with.
     */
    void SetReleasing(std::uint64_t a_bytes);
    std::uint64_t Releasing() const;

    /**
     * @brief Video memory already released and waiting in a deferred free queue. The driver still counts it as used until it is
     * freed, soon, so consumers leave it out of the use they compare with the target.
     */
    void SetPendingFrees(std::uint64_t a_bytes);
    std::uint64_t PendingFrees() const;

    /**
     * @brief Somebody waits for a_bytes more, refused at a use of a_usage (0: unknown), or with a negative a_bytes no longer does.
     * Until everybody has theirs, the target is so far under that use that what follows it makes the room.
     */
    void Want(std::int64_t a_bytes, std::uint64_t a_usage);
    /** @brief The bytes somebody waits for now. */
    std::uint64_t Wanted() const;

    /**
     * @brief Notes the process's use and returns whether it is over the target: from above Limit() until at or under Aim(). One
     * thread calls it.
     */
    bool Follow(std::uint64_t a_usage, std::uint64_t a_driverBudget);
    /** @brief Follow's last answer. */
    bool Over() const;
    /** @brief The driver's budget at the last Follow. 0 before the first. */
    std::uint64_t DriverBudget() const;

private:
    std::uint64_t Share(std::uint64_t a_driverBudget, float a_percent) const;
    // a_limit, or what makes the room somebody waits for if that is less.
    std::uint64_t WithWanted(std::uint64_t a_limit) const;

    std::atomic<float> m_percent{ kDefaultPercent };
    std::atomic<std::uint64_t> m_testBudget{ 0 };
    std::atomic<std::uint64_t> m_releasing{ 0 };
    std::atomic<std::uint64_t> m_pendingFrees{ 0 };
    std::atomic<std::int64_t> m_wanted{ 0 };
    std::atomic<std::uint64_t> m_refusedAt{ 0 };
    std::atomic<bool> m_over{ false };
    std::atomic<std::uint64_t> m_driverBudget{ 0 };
};

}  // namespace org::services::memory
