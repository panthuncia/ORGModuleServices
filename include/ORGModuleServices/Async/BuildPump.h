#pragma once

#include <ORGModuleServices/Async/InboxQueue.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace org::async {

/** @brief What a build task is. Queued stages run first, then pipeline builds, then a reload's work, then background builds. */
enum class BuildKind : std::uint8_t {
    Stage,       // a shader stage: a disk cache lookup, else a compile
    Pipeline,    // a pipeline build from ready stages
    Reload,      // a stage or pipeline built again by a shader reload, whose old one is still in use
    Background,  // a build nothing waits for yet (BackgroundBuild)
};
inline constexpr std::size_t kBuildKinds = 4;

/** @brief The two runner pools: foreground runners take every kind but Background, background runners every kind. */
enum class BuildPool : std::uint8_t {
    Foreground,
    Background,
};

/** @brief The pump's tasks since the last BuildPump::TakeStats, by BuildKind. Times in ms. */
struct BuildPumpStats {
    struct Spread {
        float p50 = 0, p95 = 0, max = 0, total = 0;
    };
    struct Kind {
        std::uint32_t tasks = 0;
        Spread wait;  // queued until a runner took it
        Spread run;
    };
    std::array<Kind, kBuildKinds> kinds;
    std::uint32_t deepest = 0;      // the most tasks queued at once
    std::uint32_t peakRunning = 0;  // the most tasks running at once
    unsigned width = 0;             // foreground runners allowed now
    unsigned backgroundWidth = 0;   // background runners allowed now
};

/**
 * @brief The foreground builds: the ones something waits for (every kind but BuildKind::Background). A batch
 * starts when one is queued with none in flight and ends when the last finishes. total and finished count the batch's tasks.
 */
struct ForegroundBuildProgress {
    bool active = false;  // tasks queued or running
    std::uint64_t total = 0;
    std::uint64_t finished = 0;
    double seconds = 0.0;  // since the batch started
};

/**
 * @brief A lock-free, width-limited pump for shader compiles and pipeline builds onto two runner pools of the host's scheduler.
 *
 * Tasks queue without bound. Foreground runners, at most width(Foreground) at once, take shader stages, pipeline builds and
 * reloads' work.
 * Background runners, at most width(Background) at once, take every kind, background builds last. A compile can block in the
 * compiler for seconds, so the widths keep workers free for the host's other jobs; the host widens Background while nothing else
 * needs the workers (no frame renders, or foreground builds are queued, GetForegroundBuildProgress) and narrows it otherwise.
 * Widths are read again at each dispatch, so a narrowed pool sheds runners as their tasks end. A runner gives its slot back only
 * once its count reads zero, then looks once more, so a push that found every slot taken is never left without a runner.
 *
 * Shader stages run before queued pipeline builds. A stage is mostly a disk cache hit of a few milliseconds, and a pipeline build
 * can take a hundred; a stage behind a load's builds would hold its pipeline, and what draws with it, for seconds. A reload can
 * queue thousands of compiles of seconds each, and what they replace still draws, so a pipeline that is missing goes first. Background
 * builds run last: a cold startup can queue over a thousand of them, and builds something waits for must not queue behind them.
 *
 * Nothing waits for a task; a task that throws is ignored (tasks report failures through their own results). Submit is safe from
 * any thread. The pump must outlive its runners: hosts usually never destroy it.
 */
class BuildPump {
public:
    struct Host {
        /** @brief Runs a_run once on a worker of a_pool's class. Required. */
        std::function<void(BuildPool a_pool, std::function<void()> a_run)> dispatch;
        /** @brief How many runners a_pool may have now, at least 1. Required. */
        std::function<unsigned(BuildPool a_pool)> width;
        /** @brief Whether to record the waits and run times TakeStats reports. Off when empty. */
        std::function<bool()> recordStats;
    };

    explicit BuildPump(Host a_host);
    BuildPump(const BuildPump&) = delete;
    BuildPump& operator=(const BuildPump&) = delete;

    /** @brief Queues a_task as a_kind. Always accepts it. Any thread. */
    bool Submit(BuildKind a_kind, std::function<void()> a_task);

    /** @brief A submitter for a_kind, for services that take one (ProgramService, BuildPipeline). */
    std::function<bool(std::function<void()>)> Submitter(BuildKind a_kind);

    /** @brief The stats since the last call; empty spreads unless Host::recordStats was on. Any thread. */
    BuildPumpStats TakeStats();

    /** @brief The time every task ran so far, summed over the threads that ran them. Any thread. */
    std::uint64_t BusyNanoseconds() const { return m_busyNanoseconds.load(std::memory_order_relaxed); }

    /** @brief Any thread. Read relaxed: the counts can lag each other by a task. */
    ForegroundBuildProgress Progress() const;

private:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;
    struct Item {
        Task task;
        Clock::time_point queued;
    };
    struct Pool {
        BuildPool which;
        std::atomic<unsigned> runners{ 0 };
    };

    unsigned Width(const Pool& a_pool) const { return m_host.width(a_pool.which); }
    std::int64_t Queued(const Pool& a_pool) const { return (&a_pool == &m_foreground ? m_foregroundQueued : m_queued).load(); }
    bool Stats() const { return m_host.recordStats && m_host.recordStats(); }
    bool TakeRunner(Pool& a_pool);
    // Holds a runner slot of a_pool.
    void Dispatch(Pool& a_pool);
    void Run(Pool& a_pool);

    Host m_host;
    std::array<InboxQueue<Item>, kBuildKinds> m_tasks;  // BuildKind order: stages first; runners never spin on each other
    // Tasks queued: all kinds, and the foreground runners' (all but background builds). A pop may precede its push's count, so these
    // can read below zero for a moment.
    std::atomic<std::int64_t> m_queued{ 0 }, m_foregroundQueued{ 0 };
    Pool m_foreground{ BuildPool::Foreground };
    Pool m_background{ BuildPool::Background };
    // Tasks running now, the most at once since the last stats take, and the time all tasks ran (for builds at once on average).
    std::atomic<unsigned> m_running{ 0 }, m_peakRunning{ 0 };
    std::atomic<std::uint64_t> m_busyNanoseconds{ 0 };
    // Foreground builds: queued and finished so far, in flight, and the current batch's start.
    std::atomic<std::uint64_t> m_foregroundSubmitted{ 0 }, m_foregroundFinished{ 0 }, m_batchBase{ 0 };
    std::atomic<std::int64_t> m_foregroundInFlight{ 0 };
    std::atomic<Clock::rep> m_batchStart{ 0 };
    // Each kind's queue waits and run times in ms, and the deepest queue, under m_statsLock.
    std::mutex m_statsLock;
    std::array<std::vector<float>, kBuildKinds> m_waits, m_runs;
    std::int64_t m_deepest = 0;
};

/**
 * @brief A build queued as BuildKind::Background. Promote queues it again as BuildKind::Pipeline, for when something asks for it. It
 * runs once, from whichever queue reaches it first. Any thread.
 */
class BackgroundBuild {
public:
    void Promote();

private:
    friend std::function<bool(std::function<void()>)> BackgroundSubmitter(BuildPump& a_pump, std::shared_ptr<BackgroundBuild> a_handle);
    struct State;
    std::shared_ptr<State> state;
};

/** @brief A submitter on a_pump whose task queues as BuildKind::Background, or as BuildKind::Pipeline once a_handle was promoted. */
std::function<bool(std::function<void()>)> BackgroundSubmitter(BuildPump& a_pump, std::shared_ptr<BackgroundBuild> a_handle);

}  // namespace org::async
