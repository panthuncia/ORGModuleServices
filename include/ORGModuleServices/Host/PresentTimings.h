#pragma once

// GPU times per Present, from the graph's own timestamp queries.
//
// The owner reports each epoch it submits and each Present. The host's completed-frame callback queues each epoch's ranges from
// any thread, without a lock. At a Present the owner matches them with the epochs it submitted, and gets every earlier Present
// whose epochs have all completed. A Present whose epochs never all complete is handed on after a while as it is.

#include <Render/Runtime/EventQueue.h>
#include <Render/Runtime/IStatisticsService.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

namespace org::services::host {

/** @brief The queue a range ran on. Ticks compare only within one queue. */
using Queue = rhi::QueueKind;
using RangeKind = org::runtime::TimestampRangeKind;

/** @brief A completed timestamp pair that owns its name (org::runtime::CompletedTimestamp). */
struct Range {
    std::string name;
    Queue queue = Queue::Graphics;
    RangeKind kind = RangeKind::Pass;
    bool replayed = false;  // from a kept recording's own queries
    std::uint32_t occurrence = 0;
    std::uint64_t beginTick = 0;
    std::uint64_t endTick = 0;
    double ms = 0.0;

    /** @brief Whether both of its queries were written. */
    [[nodiscard]] bool Timed() const { return beginTick && endTick >= beginTick; }
};

struct Epoch {
    std::uint64_t hostFrame = 0;
    std::uint32_t id = 0;          // the owner's name for it
    std::uint64_t ownerFrame = 0;  // the owner's frame at the submission
    bool completed = false;
    std::vector<Range> ranges;  // empty when the epoch carried no timestamps
};

/** @brief The epochs submitted since the Present before. */
struct Frame {
    std::uint64_t present = 0;    // the Presents before it
    bool complete = false;        // every epoch completed; false when the frame was given up
    double msPerTick = 0.0;       // the graphics queue's
    std::vector<Epoch> epochs;    // in submission order
    std::vector<Range> external;  // AddExternalRange's

    [[nodiscard]] bool Timed() const;
};

class PresentTimings {
public:
    struct Desc {
        // A Present whose epochs have not all completed this many Presents later is given up.
        std::uint64_t patiencePresents = 32;
        // AddExternalRange's ranges kept while no Present waits for its epochs (a loading screen).
        std::size_t heldExternalRanges = 64;
    };

    PresentTimings() = default;
    explicit PresentTimings(Desc desc) : m_desc(desc) {}
    PresentTimings(const PresentTimings&) = delete;
    PresentTimings& operator=(const PresentTimings&) = delete;

    /** @brief Owner, after the host submitted the epoch of hostFrame. */
    void OnEpochSubmitted(std::uint64_t hostFrame, std::uint32_t id, std::uint64_t ownerFrame);

    /**
     * @brief The host's completed-frame callback: hostFrame's completed ranges, from stats. Any thread. The host calls it once per
     * queue, and an epoch counts as completed from the first call.
     */
    void OnCompletedFrame(std::uint64_t hostFrame, const org::runtime::IStatisticsService& stats);
    void OnCompletedFrame(std::uint64_t hostFrame, std::vector<Range> ranges, double msPerTick);

    /**
     * @brief Any thread. A range timed outside the graph's own queries. It joins the newest Present still waiting for its epochs,
     * or the next one with an epoch, so it adds no frame of its own.
     */
    void AddExternalRange(Range range);

    /** @brief Owner, at Present. The earlier Presents that had epochs and are now complete or given up, oldest first. */
    [[nodiscard]] std::vector<Frame> OnPresent();

    /** @brief Owner. The Presents so far, which is Frame::present of the epochs submitted now. */
    [[nodiscard]] std::uint64_t Presents() const { return m_presents; }

private:
    static constexpr std::uint64_t kExternal = ~0ull;
    struct Completion {
        std::uint64_t hostFrame = kExternal;  // kExternal for AddExternalRange's
        double msPerTick = 0.0;
        std::vector<Range> ranges;
    };
    void Take(Completion&& completion);

    Desc m_desc;
    org::runtime::EventQueue<Completion, 256> m_completions;
    // The owner's.
    std::vector<Epoch> m_submitted;  // since the last Present
    std::deque<Frame> m_pending;     // oldest first
    std::vector<Range> m_external;   // ranges waiting for a Present with epochs
    std::uint64_t m_presents = 0;
};

/** @brief One queue's timed ranges over some epochs, by begin. */
struct QueueTimes {
    struct Item {
        const Range* range = nullptr;
        const Epoch* epoch = nullptr;
        double selfMs = 0.0;  // from the end of the ranges before it, so that overlapping ranges are not counted twice
    };
    std::vector<Item> items;
    double busyMs = 0.0;  // the self times' sum
    double spanMs = 0.0;  // from the first begin to the last end; only for the graphics queue, whose tick length a frame has
};

/** @brief kinds names the kinds that count. Leave out RangeKind::Sub, which lies inside its pass. */
[[nodiscard]] QueueTimes TimesOf(std::span<const Epoch> epochs, Queue queue, std::initializer_list<RangeKind> kinds, double msPerTick);

}  // namespace org::services::host
