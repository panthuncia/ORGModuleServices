#pragma once

#include <ORGModuleServices/Async/GraphScheduler.h>
#include <ORGModuleServices/Async/GraphSchedulingLayout.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace org::async {

// A GraphScheduler whose job classes run on pools of threads: the interface that lanes, builds and the graph's task service
// run on. TbbScheduler implements it. A host that shares another program part's scheduler implements it over that one.
class PoolScheduler : public GraphScheduler {
public:
    // The classes. TaskClass::lane is always 0.
    static constexpr TaskClass Coordinator{0, 0};  // a strand: one job at a time, in dispatch order, at high priority
    static constexpr TaskClass Preparation{0, 1};  // runners at normal priority
    static constexpr TaskClass Scene{0, 2};        // a second strand
    static constexpr TaskClass Streaming{0, 3};    // the blocking lane: file reads, program builds, work that waits on locks
    static constexpr TaskClass Background{0, 4};   // runners at low priority
    static constexpr std::size_t kDomains = 5;
    static constexpr unsigned kDefaultStreamingWorkers = 2;
    static constexpr GraphSchedulingLayout Layout{1, kDomains, Coordinator, Coordinator};
    // Statistics rows: one per domain, then frame-critical jobs, then host jobs.
    static constexpr std::size_t kFrameCriticalRow = kDomains;
    static constexpr std::size_t kHostJobRow = kDomains + 1;
    static constexpr std::size_t kRows = kDomains + 2;
    // External enqueues: buckets of their duration, bucket b holding [2^(b-1), 2^b) microseconds (bucket 0: under 1 us).
    static constexpr std::size_t kEnqueueBuckets = 14;

    // The counts of a scheduler that samples its occupancy: samples, and in how many of them a kind of thread sat idle while work it could take
    // waited.
    struct Occupancy {
        std::uint64_t samples = 0;
        // Host jobs waited while a worker was idle (workers cannot run host jobs: the host threads are too few).
        std::uint64_t hostJobsWaitWorkerIdle = 0;
        // Frame-critical or Preparation jobs waited while a worker was idle (a wake under way, or every runner taken).
        std::uint64_t jobsWaitWorkerIdle = 0;
        // Preparation jobs waited while a host thread that may take them was idle.
        std::uint64_t preparationWaitsHostIdle = 0;
        // Sums over the samples, for means: workers in a job or a loop's chunk, host threads in a host job, in a
        // Preparation job, and jobs waiting (frame-critical and Preparation; host jobs).
        std::uint64_t workersBusy = 0, hostsInHostJobs = 0, hostsInPreparation = 0, jobsWaiting = 0, hostJobsWaiting = 0;
    };

    struct Statistics {
        std::uint64_t accepted = 0, completed = 0, cancelled = 0, rejected = 0, failed = 0;
        // Per row (kRows): queued is accepted and not yet started, delayed jobs included.
        std::vector<std::size_t> queued, active, highWater;
        // Dispatches from threads outside every arena, which oneTBB's market takes a lock for (cpu-scheduling.md, Q-4).
        std::array<std::uint64_t, kEnqueueBuckets> externalEnqueues{};
        std::uint64_t maxExternalEnqueueNanoseconds = 0;
        // Per row (kRows), over the scheduler's life: jobs run, the time they ran, the time they waited between their
        // dispatch (or their due time) and their start, and the longest wait.
        std::vector<std::uint64_t> runs, runNanoseconds, waitNanoseconds, maxWaitNanoseconds;
        // Runners started per job class (kRows; the strands, the blocking lane and host jobs have none): the workers called in.
        std::vector<std::uint64_t> runnerStarts;
        // Preparation jobs host threads ran, and their time.
        std::uint64_t hostPreparationJobs = 0, hostPreparationNanoseconds = 0;
        // Time workers spent in jobs and loop chunks, and host threads in host jobs.
        std::uint64_t workerBusyNanoseconds = 0, hostJobNanoseconds = 0;
        Occupancy occupancy;
    };

    // Cumulative statistics per ParallelFor name. A reporter takes deltas.
    struct ParallelForStatistics {
        std::string name;
        std::uint64_t calls = 0;                     // calls with a_count > 0
        std::uint64_t chunks = 0, helperChunks = 0;  // every chunk, and those another thread ran
        // Calls whose caller still waited after its last chunk, and how long: the time other threads held the rest.
        std::uint64_t blocked = 0;
        std::uint64_t blockedNanoseconds = 0, maxBlockedNanoseconds = 0;  // max since start, or since the last take
    };

    // A job something waits on every frame, on the frame-critical runners at high priority. Never runs inline.
    virtual bool DispatchFrameCritical(const Scope& a_scope, std::string_view a_name, Task a_task) = 0;

    // For work that may not hold up the frame's: a loop with these limits takes at most this much.
    struct LoopLimits {
        bool normalPriority = false;  // never frame priority
        unsigned maxWorkers = ~0u;    // the most workers beside the caller; 0 runs the loop on the caller alone
    };
    // Runs a_body(begin, end) over [0, a_count) in chunks of a_grain, and returns once all ran. Chunks are exactly
    // [k * grain, min(count, (k + 1) * grain)), so callers may index results by a_begin / grain. The caller enters a
    // ParallelFor arena at its job's priority (frame for frame work and for threads outside every arena, normal for the
    // rest), runs chunks itself and, while it waits, only this call's chunks. When a chunk throws, the others still run and the
    // first exception is rethrown.
    void ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain,
        const std::function<void(std::size_t, std::size_t)>& a_body) {
        ParallelFor(a_name, a_count, a_grain, a_body, LoopLimits{});
    }
    virtual void ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain,
        const std::function<void(std::size_t, std::size_t)>& a_body, LoopLimits a_limits) = 0;

    // Any thread. Background jobs, those already queued included, may use every worker while a_wide, else a quarter of them (at
    // least one; running jobs finish). For a host
    // whose frame work stops, such as a loading screen (cpu-scheduling.md, Q-2).
    virtual void SetBackgroundWide(bool a_wide) = 0;
    [[nodiscard]] virtual unsigned BackgroundLimit() const noexcept = 0;

    // The worker count.
    [[nodiscard]] virtual unsigned Workers() const noexcept = 0;
    // How many of a domain's jobs run at once at most: 1 for a strand, the blocking lane's threads, an arena's slots.
    [[nodiscard]] virtual unsigned Workers(std::uint32_t a_domain) const noexcept = 0;
    // How many frame-critical jobs run at once: the frame-job arena's slots.
    [[nodiscard]] virtual unsigned FrameJobs() const noexcept = 0;

    [[nodiscard]] virtual Statistics GetStatistics() const = 0;
    // Every ParallelFor name seen so far. a_takePeaks resets each maxBlockedNanoseconds once read.
    [[nodiscard]] virtual std::vector<ParallelForStatistics> GetParallelForStatistics(bool a_takePeaks = false) const = 0;

    [[nodiscard]] GraphSchedulingLayout SchedulingLayout() const noexcept { return Layout; }
};

} // namespace org::async
