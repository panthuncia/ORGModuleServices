#pragma once

#include <ORGModuleServices/Async/GraphScheduler.h>
#include <ORGModuleServices/Async/GraphSchedulingLayout.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace org::async {

// A GraphScheduler on oneTBB. One fixed set of workers serves the job classes by priority:
// - frame (high): frame-critical jobs (FrameJobs() at once), and the serial strands (Coordinator, Scene), each in an arena
//   of one slot;
// - normal: Preparation jobs (Workers(Preparation) at once);
// - background (low): long jobs that cannot be split (Background), BackgroundLimit() at once;
// - ParallelFor: arenas of 1, 3, 7, ... workers and all of them, at frame or normal priority; a loop enters the narrowest
//   with a thread for each chunk.
// A job class keeps its jobs in one FIFO queue of its own. Runners take them: a runner is a task in an arena of one worker
// slot (a class has as many of these arenas as jobs it runs at once), runs one job, and enqueues itself again while jobs
// wait. A dispatch starts a runner only when the jobs waiting outnumber the runners about to take one, so a job wakes at
// most one worker, and a burst wakes as many as it can use: oneTBB calls in every slot of an arena that gets work while
// idle, and each worker called in searches before it sleeps. oneTBB moves workers between arenas at task boundaries,
// highest priority first, so frame work never waits behind a preparation queue, only behind running jobs. Workers leave an
// arena as soon as it runs out of work (oneTBB's leave_policy::fast preview; the library must be built with
// __TBB_PREVIEW_PARALLEL_PHASE). Workers run at normal OS priority, and at below normal while in a background arena.
//
// The worker count is the process's CPUs (its affinity at start) less the host's hot threads and host threads, at least one.
// The blocking lane (Streaming) has its own threads at the lowest priority, outside that count: its jobs wait on files and
// locks. The host threads (DispatchHostJob) are the scheduler's too, at normal priority and outside the arenas, for a host
// whose jobs keep per-thread state that only a fixed set of threads may hold, such as a game's job lists. They are part of
// the same budget: a host thread runs host jobs first, and while none wait it takes Preparation jobs that no worker is free
// for, keeping Desc::hostThreadsKeptFree of them for host jobs. Delayed jobs wait on one timer thread, which only hands them
// on when they are due.
//
// Dispatch never runs a job inline. Exceptions a job throws go to its scope, whose Wait rethrows the first. Scope waits and
// Shutdown are for teardown and tests, not for steady-state work.
class TbbScheduler final : public GraphScheduler {
    struct State;

public:
    // The classes. TaskClass::lane is always 0.
    static constexpr TaskClass Coordinator{0, 0};  // a strand in the frame arena: one job at a time, in dispatch order
    static constexpr TaskClass Preparation{0, 1};  // the normal arena
    static constexpr TaskClass Scene{0, 2};        // a second strand in the frame arena
    static constexpr TaskClass Streaming{0, 3};    // the blocking lane: file reads, program builds, work that waits on locks
    static constexpr TaskClass Background{0, 4};   // the background arena
    static constexpr std::size_t kDomains = 5;
    static constexpr unsigned kDefaultStreamingWorkers = 2;
    static constexpr GraphSchedulingLayout Layout{1, kDomains, Coordinator, Coordinator};
    // Statistics rows: one per domain, then frame-critical jobs, then host jobs.
    static constexpr std::size_t kFrameCriticalRow = kDomains;
    static constexpr std::size_t kHostJobRow = kDomains + 1;
    static constexpr std::size_t kRows = kDomains + 2;
    // External enqueues: buckets of their duration, bucket b holding [2^(b-1), 2^b) microseconds (bucket 0: under 1 us).
    static constexpr std::size_t kEnqueueBuckets = 14;

    // What a thread is, for Desc::onThreadStart.
    enum class ThreadRole { Worker, Blocking, Timer, Host };

    struct Desc {
        // Threads outside the scheduler that run most of the time (a game's main thread, a render thread). The workers are
        // the process's CPUs less these, at least one. Ignored when workers is set.
        unsigned hotThreads = 1;
        // The worker count. Zero: the process's CPUs less hotThreads and hostThreads.
        unsigned workers = 0;
        unsigned streamingWorkers = kDefaultStreamingWorkers;
        // The host threads, which run only host jobs. Zero: none, and DispatchHostJob refuses.
        unsigned hostThreads = 0;
        // Thread names are "<namePrefix> task worker N", "<namePrefix> blocking worker N", "<namePrefix> host worker N",
        // "<namePrefix> scheduler timer".
        std::string namePrefix = "ORG";
        // Host threads that never take Preparation jobs, so that a host job always finds one free at once: a Preparation
        // job may run for milliseconds, and the host's jobs (a game's frame jobs) are waited for every frame. Ignored with
        // no host threads; at least one host thread always may take them.
        unsigned hostThreadsKeptFree = 1;
        // The timer thread samples the scheduler's occupancy every millisecond (Statistics::occupancy). A diagnostic.
        bool sampleOccupancy = false;
        // Runs once on each of the scheduler's threads, before its first job: a worker at its first arena entry, the
        // blocking, host and timer threads at start. For per-thread state the host's jobs need.
        std::function<void(ThreadRole, unsigned index)> onThreadStart;
    };

    // Desc::sampleOccupancy's counts: samples, and in how many of them a kind of thread sat idle while work it could take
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

    // Sets oneTBB's global worker limit for the scheduler's life.
    explicit TbbScheduler(Desc a_desc = {});
    ~TbbScheduler() override;
    TbbScheduler(const TbbScheduler&) = delete;
    TbbScheduler& operator=(const TbbScheduler&) = delete;

    // The worker count for a host with a_hotThreads hot threads: the process's CPUs less those, at least one.
    [[nodiscard]] static unsigned DefaultWorkers(unsigned a_hotThreads);
    // The process's CPUs as oneTBB sees them: its affinity mask when oneTBB first started.
    [[nodiscard]] static unsigned ProcessCpus();

    [[nodiscard]] Scope CreateScope(std::string_view name) override;
    bool Dispatch(const Scope&, TaskClass, TaskDispatch, std::string_view, Task, TaskTraceMetadata = {}) override;
    bool DispatchAfter(const Scope&, std::chrono::steady_clock::duration, TaskClass, std::string_view, Task) override;

    // A job something waits on every frame, in the frame arena. Never runs inline.
    bool DispatchFrameCritical(const Scope& a_scope, std::string_view a_name, Task a_task);
    // Where a host job goes in the host threads' queue: after the queued ones, or ahead of them (a continuation that something
    // waits on).
    enum class HostOrder { Last, First };
    // A host job, on the host threads in push order (or ahead, with HostOrder::First). Never runs inline.
    bool DispatchHostJob(const Scope& a_scope, std::string_view a_name, Task a_task, HostOrder a_order = HostOrder::Last);

    // Runs a_body(begin, end) over [0, a_count) in chunks of a_grain, and returns once all ran. Chunks are exactly
    // [k * grain, min(count, (k + 1) * grain)), so callers may index results by a_begin / grain. The caller enters a
    // ParallelFor arena at its job's priority (frame for frame work and for threads outside every arena, normal for the
    // rest), runs chunks itself and, while it waits, only this call's chunks. When a chunk throws, the others still run and the
    // first exception is rethrown.
    void ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain,
        const std::function<void(std::size_t, std::size_t)>& a_body);

    // Any thread. Background jobs may use every worker while a_wide, else a quarter of them (at least one). For a host
    // whose frame work stops, such as a loading screen (cpu-scheduling.md, Q-2).
    void SetBackgroundWide(bool a_wide);
    [[nodiscard]] unsigned BackgroundLimit() const noexcept;

    // The worker count.
    [[nodiscard]] unsigned Workers() const noexcept;
    // How many of a domain's jobs run at once at most: 1 for a strand, the blocking lane's threads, an arena's slots.
    [[nodiscard]] unsigned Workers(std::uint32_t a_domain) const noexcept;
    // How many frame-critical jobs run at once: the frame-job arena's slots.
    [[nodiscard]] unsigned FrameJobs() const noexcept;
    // How many host jobs run at once: the host threads.
    [[nodiscard]] unsigned HostJobs() const noexcept;
    // The calling thread's slot: in a job of a class, its runner's index, below the class's width (FrameJobs() in a
    // frame-critical job); in a loop's chunk, its slot in that loop's arena; none outside every arena and in host threads'
    // jobs. One thread at a time holds a slot.
    [[nodiscard]] static std::optional<unsigned> CurrentArenaSlot() noexcept;

    // Whether the calling thread is a worker, blocking, host or timer thread of a TbbScheduler.
    [[nodiscard]] static bool OnSchedulerThread() noexcept;
    // Whether the calling thread is a host thread of a TbbScheduler.
    [[nodiscard]] static bool OnHostThread() noexcept;
    // The class of the job the calling thread runs, or none. Frame-critical jobs have none.
    [[nodiscard]] static std::optional<TaskClass> CurrentClass() noexcept;

    [[nodiscard]] Statistics GetStatistics() const;
    // Every ParallelFor name seen so far. a_takePeaks resets each maxBlockedNanoseconds once read.
    [[nodiscard]] std::vector<ParallelForStatistics> GetParallelForStatistics(bool a_takePeaks = false) const;

    [[nodiscard]] GraphSchedulingLayout SchedulingLayout() const noexcept { return Layout; }
    [[nodiscard]] std::uint32_t DomainCount() const noexcept { return static_cast<std::uint32_t>(kDomains); }
    // Where ParallelFor-shaped jobs go: Preparation.
    [[nodiscard]] TaskClass ParallelClass() const noexcept { return Preparation; }

    // Teardown. Later dispatches are refused, queued and delayed jobs run as cancelled, running ones finish. Calling it from
    // a job of this scheduler is an error.
    void Shutdown();

private:
    std::shared_ptr<State> state;
};

} // namespace org::async
