#pragma once

// GPU timings per Present, from the graph's own timestamp queries.
//
// The host tells it each epoch it submits and each Present. The runtime's completed-frame callback brings each epoch's
// completed timestamp ranges, and a Present's ranges are handed on once every epoch submitted in it has completed. A Present
// whose epochs never all complete (an epoch of a failed graph) is given up after a while.

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace org::runtime {
class IStatisticsService;
}

namespace org::services::host {

/** @brief The queue a range ran on. Ticks compare only within one queue. */
enum class Queue : std::uint8_t {
    Graphics,
    Compute,
    Copy,
};

enum class RangeKind : std::uint8_t {
    Pass,
    Barrier,  // a barrier batch of a kept recording
    Sub,      // nested in its pass's range
};

struct Range {
    std::string name;
    Queue queue = Queue::Graphics;
    RangeKind kind = RangeKind::Pass;
    std::uint64_t beginTick = 0;
    std::uint64_t endTick = 0;
    double ms = 0.0;
    std::int64_t submitQpc = 0;   // the host's clock when the owner submitted the range's epoch (OnEpochSubmitted)
    const char* stage = nullptr;  // the epoch's label, for the per-stage rows
};

/** @brief The graph's ranges of one Present, from every epoch submitted since the one before. */
struct Frame {
    std::uint64_t present = 0;  // the Presents before it
    std::uint32_t window = 0;
    std::uint32_t epochs = 0;
    double graphicsMsPerTick = 0.0;
    std::vector<Range> ranges;
};

class PresentTimings {
public:
    struct Desc {
        // The host completes a frame a few frames after it ran, and a frame runs at most one host frame per epoch.
        std::size_t epochRing = 512;
        // A Present whose epochs have not all completed this many Presents later is given up.
        std::uint64_t patiencePresents = 32;
        // AddExternalRange's ranges kept while no Present waits for its epochs (a loading screen).
        std::size_t heldExternalRanges = 64;
    };

    PresentTimings();
    explicit PresentTimings(Desc desc);
    PresentTimings(const PresentTimings&) = delete;
    PresentTimings& operator=(const PresentTimings&) = delete;

    /** @brief Owner, after the host submitted the epoch of hostFrame at submitTime (the host's clock), labelled stage. */
    void OnEpochSubmitted(std::uint64_t hostFrame, const char* stage, std::int64_t submitTime);

    /** @brief The host's completed-frame callback: hostFrame's completed ranges, from stats. Any thread. */
    void OnCompletedFrame(std::uint64_t hostFrame, const org::runtime::IStatisticsService& stats);

    /**
     * @brief Any thread. A range timed outside the graph's own queries. It joins the newest Present still waiting for its epochs,
     * or the next one to submit an epoch, so it adds no frame of its own. Use RangeKind::Sub to keep it out of the queue walk.
     */
    void AddExternalRange(Range range);

    /**
     * @brief Owner, at Present. Moves every earlier Present whose epochs have all completed into completed (cleared first),
     * oldest first. Returns how many were given up incomplete.
     */
    std::uint64_t OnPresent(std::vector<Frame>& completed);

    /** @brief Owner. Frames from the next one on carry window. */
    void SetWindow(std::uint32_t window);

    /** @brief The Presents given up incomplete so far. */
    [[nodiscard]] std::uint64_t Dropped();

private:
    struct Submitted {
        std::uint64_t hostFrame = ~0ull;
        std::uint64_t present = 0;
        std::int64_t time = 0;
        const char* stage = nullptr;
    };
    struct Pending {
        Frame frame;
        std::uint32_t completed = 0;
    };

    Desc m_desc;
    std::mutex m_mutex;  // the host's completion thread reads these
    std::vector<Submitted> m_epochs;
    std::map<std::uint64_t, Pending> m_pending;
    std::uint64_t m_present = 0;
    std::uint32_t m_window = 0;
    std::uint64_t m_dropped = 0;
    std::vector<Range> m_external;  // AddExternalRange's ranges waiting for a Present with epochs
};

}  // namespace org::services::host
