#pragma once

#include <ORGModuleServices/Async/PoolScheduler.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace org::async {

// A PoolScheduler on oneTBB. One fixed set of workers serves the job classes by priority:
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
class TbbScheduler final : public PoolScheduler {
    struct State;

public:
    struct Desc {
        // Threads outside the scheduler that run most of the time (a game's main thread, a render thread). The workers are
        // the process's CPUs less these and the host threads, at least one. Ignored when workers is set.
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
        // The timer thread samples the scheduler's occupancy every millisecond (Statistics::occupancy). A diagnostic; the
        // counts only it reads are kept only with it on.
        bool sampleOccupancy = false;
    };

    // Sets oneTBB's global worker limit for the scheduler's life.
    // Two constructors, not a default argument: Desc's member initializers are not complete inside the class for Clang.
    TbbScheduler() : TbbScheduler(Desc{}) {}
    explicit TbbScheduler(Desc a_desc);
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

    // A job something waits on every frame, on the frame-critical runners at high priority. Never runs inline.
    bool DispatchFrameCritical(const Scope& a_scope, std::string_view a_name, Task a_task) override;
    // Where a host job goes in the host threads' queue: after the queued ones, or ahead of them (a continuation that something
    // waits on).
    enum class HostOrder { Last, First };
    // A host job, on the host threads in push order (or ahead, with HostOrder::First). Never runs inline.
    bool DispatchHostJob(const Scope& a_scope, std::string_view a_name, Task a_task, HostOrder a_order = HostOrder::Last);

    void ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain,
        const std::function<void(std::size_t, std::size_t)>& a_body, LoopLimits a_limits) override;
    using PoolScheduler::ParallelFor;

    void SetBackgroundWide(bool a_wide) override;
    [[nodiscard]] unsigned BackgroundLimit() const noexcept override;
    [[nodiscard]] unsigned Workers() const noexcept override;
    [[nodiscard]] unsigned Workers(std::uint32_t a_domain) const noexcept override;
    [[nodiscard]] unsigned FrameJobs() const noexcept override;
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

    [[nodiscard]] Statistics GetStatistics() const override;
    [[nodiscard]] std::vector<ParallelForStatistics> GetParallelForStatistics(bool a_takePeaks = false) const override;

    // Teardown. Later dispatches are refused, queued and delayed jobs run as cancelled, running ones finish. Calling it from
    // a job of this scheduler is an error.
    void Shutdown();

private:
    std::shared_ptr<State> state;
};

} // namespace org::async
