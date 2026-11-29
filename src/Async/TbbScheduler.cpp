// TbbScheduler: the oneTBB arenas, two strands, the blocking lane, the host threads, the timer thread, scopes and ParallelFor.
#include <ORGModuleServices/Async/TbbScheduler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/concurrent_unordered_map.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/info.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/partitioner.h>
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_scheduler_observer.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#ifdef ORG_ASYNC_TRACY
#include <tracy/Tracy.hpp>
#define ORG_SCHEDULER_ZONE(name) ZoneScopedN(name)
#else
#define ORG_SCHEDULER_ZONE(name)
#endif

namespace org::async {

namespace {

constexpr std::uint32_t kNoClass = ~0u;
// The frame-critical and host jobs' classes: rows of their own, no TaskClass.
constexpr std::uint32_t kFrameCritical = static_cast<std::uint32_t>(TbbScheduler::kFrameCriticalRow);
constexpr std::uint32_t kHostJob = static_cast<std::uint32_t>(TbbScheduler::kHostJobRow);
// Threads that may enter one ParallelFor arena at once besides its workers (a render thread, a main thread, jobs that loop).
// A further one waits until a slot frees.
constexpr unsigned kEnteringSlots = 4;

// An arena of the scheduler, and whether it is frame work (its ParallelFors then run at high priority).
struct ArenaInfo {
    tbb::task_arena* arena = nullptr;
    bool frame = false;
};

// The scheduler whose job the calling thread runs, and that job's class.
thread_local const void* t_scheduler = nullptr;
thread_local std::uint32_t t_class = kNoClass;
// One of a scheduler's own threads.
thread_local bool t_schedulerThread = false;
// A blocking-lane thread: its ParallelFors run at normal priority, not frame priority.
thread_local bool t_blockingLane = false;
// A host thread.
thread_local bool t_hostThread = false;
// The scheduler's arena the calling thread is in, or null. oneTBB's own thread index does not tell: a thread outside every
// arena that enqueues is attached to an implicit arena of its own.
thread_local const ArenaInfo* t_arena = nullptr;

enum class OsPriority { Lowest, BelowNormal, Normal, AboveNormal };

// Sets the calling thread's OS priority, skipping the call when it already has it.
void SetOsPriority(OsPriority a_priority) {
    thread_local int applied = -1;
    if (applied == static_cast<int>(a_priority))
        return;
    applied = static_cast<int>(a_priority);
#ifdef _WIN32
    constexpr int kWin32[]{THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL};
    SetThreadPriority(GetCurrentThread(), kWin32[applied]);
#endif
}

void NameThread(const std::string& a_name) {
#ifdef _WIN32
    const std::wstring wide(a_name.begin(), a_name.end());
    SetThreadDescription(GetCurrentThread(), wide.c_str());
#else
    (void)a_name;
#endif
}

template <class T>
void RaiseTo(std::atomic<T>& a_max, T a_value) {
    for (T seen = a_max.load(std::memory_order_relaxed);
         a_value > seen && !a_max.compare_exchange_weak(seen, a_value, std::memory_order_relaxed);) {}
}

std::uint64_t NanosecondsSince(std::chrono::steady_clock::time_point a_start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a_start).count());
}

} // namespace

// The arenas' tasks hold the state, so a worker still leaving a task never outlives it.
struct TbbScheduler::State : std::enable_shared_from_this<TbbScheduler::State> {
    struct SchedulerScope;
    struct Job {
        std::shared_ptr<SchedulerScope> scope;
        Task task;
        std::uint32_t cls = kNoClass;  // a domain, kFrameCritical or kHostJob
        bool first = false;            // a host job that goes ahead of the queued ones
    };
    struct Timed {
        std::chrono::steady_clock::time_point due;
        std::uint64_t sequence = 0;
        Job job;
    };
    static bool Later(const Timed& a, const Timed& b) { return a.due == b.due ? a.sequence > b.sequence : a.due > b.due; }

    struct Row {
        std::atomic<std::size_t> queued{0}, active{0}, highWater{0};
    };

    // One job at a time, in push order, in an arena of its own with one slot. The first push of an idle strand starts a
    // drain, which runs every queued job and ends when the queue is empty.
    struct Strand {
        ArenaInfo arena;
        std::mutex mutex;
        std::deque<Job*> queue;
        bool draining = false;
    };

    // Enters an arena's workers: names the thread once, gives the host its start, sets the arena's OS priority.
    class Observer final : public tbb::task_scheduler_observer {
    public:
        Observer(const ArenaInfo& a_arena, State& a_state, OsPriority a_priority) :
            tbb::task_scheduler_observer(*a_arena.arena), arena(a_arena), state(a_state), priority(a_priority) {
            observe(true);
        }
        ~Observer() override { observe(false); }
        void on_scheduler_entry(bool a_worker) override {
            if (!a_worker)
                return;
            t_arena = &arena;
            state.StartWorker();
            SetOsPriority(priority);
        }
        void on_scheduler_exit(bool a_worker) override {
            if (!a_worker)
                return;
            t_arena = nullptr;
            SetOsPriority(OsPriority::Normal);
        }

    private:
        const ArenaInfo& arena;
        State& state;
        OsPriority priority;
    };

    // One per ParallelFor name. Never removed.
    struct ParallelForEntry {
        std::string name;
        std::atomic<std::uint64_t> calls{0}, chunks{0}, helperChunks{0}, blocked{0}, blockedNanoseconds{0}, maxBlockedNanoseconds{0};
    };
    struct NameHash {
        using transparent_key_equal = std::equal_to<>;  // lookup by string_view, so no string per call
        std::size_t operator()(std::string_view a_name) const noexcept { return std::hash<std::string_view>{}(a_name); }
    };

    Desc desc;
    unsigned workers = 1;
    unsigned frameJobs = 1, preparationJobs = 1, backgroundNarrow = 1;
    std::atomic_bool backgroundWide{false};
    std::atomic_bool stopping{false};
    // Accepted and not finished, delayed jobs included. Shutdown waits for zero.
    std::atomic<std::size_t> inflight{0};
    std::atomic<std::uint64_t> accepted{0}, completed{0}, cancelled{0}, rejected{0}, failed{0};
    std::array<Row, kRows> rows;
    std::array<std::atomic<std::uint64_t>, kEnqueueBuckets> externalEnqueues{};
    std::atomic<std::uint64_t> maxExternalEnqueue{0};
    std::atomic<unsigned> namedWorkers{0};
    tbb::concurrent_unordered_map<std::string, std::unique_ptr<ParallelForEntry>, NameHash, std::equal_to<>> parallelFor;

    std::unique_ptr<tbb::global_control> control;
    // Every arena, owned, and its observer. The ArenaInfo members point into arenas.
    std::vector<std::unique_ptr<tbb::task_arena>> arenas;
    std::vector<std::unique_ptr<Observer>> observers;
    ArenaInfo frame, preparation, backgroundNarrowArena, backgroundWideArena;
    std::array<Strand, 2> strands;  // Coordinator, Scene
    // ParallelFor's arenas, frame and normal priority, with 1, 3, 7, ... workers (one fewer than a power of two), the last
    // with every worker. A loop of n chunks runs in the narrowest that gives each chunk a thread.
    std::vector<unsigned> parallelWorkers;
    std::array<std::vector<ArenaInfo>, 2> parallel;  // [frame]

    // Threads of their own that take jobs from one queue in push order: the blocking lane and the host threads.
    struct ThreadLane {
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Job*> queue;
        std::vector<std::thread> threads;
    };
    ThreadLane blocking, hosts;

    std::mutex timerMutex;
    std::condition_variable timerWake;
    std::vector<Timed> timers;  // a heap, earliest first (Later)
    std::uint64_t timerSequence = 0;
    bool timerPurge = false;  // a scope was cancelled: its timers go now, not at their deadline
    std::thread timerThread;

    std::mutex shutdownMutex;
    bool shutDown = false;

    explicit State(Desc a_desc) : desc(std::move(a_desc)) {
        // The host threads run whenever the host's jobs do, so they come out of the default worker count.
        if (desc.workers) {
            workers = desc.workers;
        } else {
            const unsigned free = DefaultWorkers(desc.hotThreads);
            workers = free > desc.hostThreads ? free - desc.hostThreads : 1u;
        }
        // An enqueue into an idle arena calls in as many workers as the arena has slots, and each searches for work before it
        // sleeps. So the arenas that take single jobs are narrow: the workers that a burst of small jobs wakes are the ones
        // it can use (the census, 2026-11-29: 14-wide arenas kept about 4 cores of workers searching uncapped).
        frameJobs = (std::max)(2u, workers / 4);
        preparationJobs = (std::max)(2u, workers / 2);
        backgroundNarrow = (std::max)(1u, workers / 4);
        frameJobs = (std::min)(frameJobs, workers);
        preparationJobs = (std::min)(preparationJobs, workers);
        // oneTBB counts the thread that would call into it as one of the threads it allows.
        control = std::make_unique<tbb::global_control>(tbb::global_control::max_allowed_parallelism, workers + 1);
        using priority = tbb::task_arena::priority;
        frame = MakeArena(frameJobs, 0, priority::high, true, OsPriority::Normal);
        preparation = MakeArena(preparationJobs, 0, priority::normal, false, OsPriority::Normal);
        backgroundNarrowArena = MakeArena(backgroundNarrow, 0, priority::low, false, OsPriority::BelowNormal);
        backgroundWideArena = MakeArena(workers, 0, priority::low, false, OsPriority::BelowNormal);
        for (auto& strand : strands)
            strand.arena = MakeArena(1, 0, priority::high, true, OsPriority::Normal);
        for (unsigned width = 1; width < workers; width = width * 2 + 1)
            parallelWorkers.push_back(width);
        parallelWorkers.push_back(workers);
        for (const unsigned width : parallelWorkers) {
            parallel[1].push_back(MakeArena(width, kEnteringSlots, priority::high, true, OsPriority::Normal));
            parallel[0].push_back(MakeArena(width, kEnteringSlots, priority::normal, false, OsPriority::Normal));
        }
    }

    // An arena with a_workers worker slots and a_entering slots for threads that enter it. Workers leave it as soon as it
    // runs out of work: oneTBB's default keeps each one yielding for a millisecond first.
    ArenaInfo MakeArena(unsigned a_workers, unsigned a_entering, tbb::task_arena::priority a_priority, bool a_frame, OsPriority a_os) {
        auto& arena = arenas.emplace_back(std::make_unique<tbb::task_arena>(static_cast<int>(a_workers + a_entering), a_entering,
            a_priority, tbb::task_arena::leave_policy::fast));
        arena->initialize();
        auto* info = new ArenaInfo{arena.get(), a_frame};
        infos.emplace_back(info);
        observers.push_back(std::make_unique<Observer>(*info, *this, a_os));
        return *info;
    }
    // The observers keep these; they never move.
    std::vector<std::unique_ptr<ArenaInfo>> infos;

    // The narrowest ParallelFor arena with a worker for each chunk but the caller's, at a_frame's priority.
    const ArenaInfo& ParallelArena(bool a_frame, std::size_t a_chunks) const {
        std::size_t i = 0;
        while (i + 1 < parallelWorkers.size() && parallelWorkers[i] + 1 < a_chunks)
            ++i;
        return parallel[a_frame ? 1 : 0][i];
    }

    void StartWorker() {
        thread_local bool started = false;
        if (started)
            return;
        started = true;
        t_schedulerThread = true;
        const unsigned index = namedWorkers.fetch_add(1, std::memory_order_relaxed);
        NameThread(desc.namePrefix + " task worker " + std::to_string(index));
        if (desc.onThreadStart)
            desc.onThreadStart(ThreadRole::Worker, index);
    }

    void StartThreads() {
        for (unsigned i = 0; i < desc.streamingWorkers; ++i)
            blocking.threads.emplace_back([this, i] { RunLane(blocking, ThreadRole::Blocking, i); });
        for (unsigned i = 0; i < desc.hostThreads; ++i)
            hosts.threads.emplace_back([this, i] { RunLane(hosts, ThreadRole::Host, i); });
        timerThread = std::thread([this] { RunTimer(); });
    }

    ParallelForEntry& Entry(std::string_view a_name) {
        if (const auto found = parallelFor.find(a_name); found != parallelFor.end())
            return *found->second;
        auto entry = std::make_unique<ParallelForEntry>();
        entry->name = a_name;
        return *parallelFor.emplace(std::string(a_name), std::move(entry)).first->second;  // a racing insert of the name wins
    }

    static std::size_t RowOf(std::uint32_t a_class) { return a_class; }

    // Enqueues f into an arena. From a thread outside every arena it is timed: oneTBB's market takes a lock there.
    template <class F>
    void Enqueue(const ArenaInfo& a_arena, F&& f) {
        if (t_arena) {
            a_arena.arena->enqueue(std::forward<F>(f));
            return;
        }
        ORG_SCHEDULER_ZONE("OMS.Scheduler.ExternalEnqueue");
        const auto start = std::chrono::steady_clock::now();
        a_arena.arena->enqueue(std::forward<F>(f));
        const std::uint64_t nanoseconds = NanosecondsSince(start);
        std::size_t bucket = 0;
        for (std::uint64_t micros = nanoseconds / 1000; micros && bucket + 1 < kEnqueueBuckets; micros >>= 1)
            ++bucket;
        externalEnqueues[bucket].fetch_add(1, std::memory_order_relaxed);
        RaiseTo(maxExternalEnqueue, nanoseconds);
    }

    // Runs a job owned by the arena task that calls it. Isolated: while the job waits inside its own ParallelFor, this
    // thread takes only that ParallelFor's chunks, never another whole job.
    void RunIsolated(Job* a_job) {
        std::unique_ptr<Job> owned(a_job);
        tbb::this_task_arena::isolate([&] { Execute(*owned); });
    }

    // Where a due job goes.
    void Route(Job* a_job) {
        switch (a_job->cls) {
        case Coordinator.domain:
        case Scene.domain:
            PushStrand(strands[a_job->cls == Coordinator.domain ? 0 : 1], a_job);
            return;
        case Preparation.domain:
            Enqueue(preparation, [self = shared_from_this(), a_job] { self->RunIsolated(a_job); });
            return;
        case Background.domain:
            Enqueue(backgroundWide.load(std::memory_order_relaxed) ? backgroundWideArena : backgroundNarrowArena,
                [self = shared_from_this(), a_job] { self->RunIsolated(a_job); });
            return;
        case Streaming.domain:
            Push(blocking, a_job);
            return;
        case kHostJob:
            Push(hosts, a_job, a_job->first);
            return;
        default:  // frame-critical
            Enqueue(frame, [self = shared_from_this(), a_job] { self->RunIsolated(a_job); });
            return;
        }
    }

    void PushStrand(Strand& a_strand, Job* a_job) {
        {
            std::lock_guard lock(a_strand.mutex);
            a_strand.queue.push_back(a_job);
            if (a_strand.draining)
                return;
            a_strand.draining = true;
        }
        Enqueue(a_strand.arena, [self = shared_from_this(), strand = &a_strand] { self->DrainStrand(*strand); });
    }

    void DrainStrand(Strand& a_strand) {
        for (;;) {
            Job* job = nullptr;
            {
                std::lock_guard lock(a_strand.mutex);
                if (a_strand.queue.empty()) {
                    a_strand.draining = false;
                    return;
                }
                job = a_strand.queue.front();
                a_strand.queue.pop_front();
            }
            RunIsolated(job);
        }
    }

    static void Push(ThreadLane& a_lane, Job* a_job, bool a_first = false) {
        {
            std::lock_guard lock(a_lane.mutex);
            if (a_first)
                a_lane.queue.push_front(a_job);
            else
                a_lane.queue.push_back(a_job);
        }
        a_lane.wake.notify_one();
    }

    // Wakes a lane's threads, which leave once nothing is in flight while the scheduler stops.
    static void WakeAll(ThreadLane& a_lane) {
        { std::lock_guard lock(a_lane.mutex); }
        a_lane.wake.notify_all();
    }

    // A blocking-lane thread at the lowest priority, or a host thread at normal priority.
    void RunLane(ThreadLane& a_lane, ThreadRole a_role, unsigned a_index) {
        const bool host = a_role == ThreadRole::Host;
        t_schedulerThread = true;
        t_blockingLane = !host;
        t_hostThread = host;
        NameThread(desc.namePrefix + (host ? " host worker " : " blocking worker ") + std::to_string(a_index));
        SetOsPriority(host ? OsPriority::Normal : OsPriority::Lowest);
        if (desc.onThreadStart)
            desc.onThreadStart(a_role, a_index);
        for (;;) {
            Job* job = nullptr;
            {
                std::unique_lock lock(a_lane.mutex);
                a_lane.wake.wait(lock, [&] { return !a_lane.queue.empty() || (stopping.load() && inflight.load() == 0); });
                if (a_lane.queue.empty())
                    return;
                job = a_lane.queue.front();
                a_lane.queue.pop_front();
            }
            std::unique_ptr<Job> owned(job);
            Execute(*owned);
        }
    }

    void RunTimer();

    void WakeTimer() {
        {
            std::lock_guard lock(timerMutex);
            timerPurge = true;
        }
        timerWake.notify_one();
    }

    void Execute(Job& a_job);
    bool Accept(const Scope& a_scope, std::uint32_t a_class, std::chrono::steady_clock::duration a_delay, Task a_task, bool a_first = false);
};

struct TbbScheduler::State::SchedulerScope final : TaskScope {
    std::shared_ptr<State> owner;
    std::atomic_bool cancelled{false};
    std::atomic<std::size_t> pending{0};  // queued, delayed and running jobs
    // The first failure. Written when a job throws and read by Wait, both off the hot path.
    mutable std::mutex failureMutex;
    std::exception_ptr failure;
    explicit SchedulerScope(std::shared_ptr<State> a_owner) : owner(std::move(a_owner)) {}
    bool StopRequested() const noexcept override { return cancelled.load() || owner->stopping.load(); }
    void Cancel() noexcept override {
        cancelled.store(true);
        owner->WakeTimer();  // its delayed jobs go now, not at their deadline
    }
    void Wait() const override {
        if (t_scheduler == owner.get())
            throw std::logic_error("a scheduler's jobs cannot wait on its scopes");
        for (auto value = pending.load(); value != 0; value = pending.load())
            pending.wait(value);
        std::exception_ptr error;
        {
            std::lock_guard lock(failureMutex);
            error = failure;
        }
        if (error)
            std::rethrow_exception(error);
    }
};

void TbbScheduler::State::RunTimer() {
    t_schedulerThread = true;
    NameThread(desc.namePrefix + " scheduler timer");
    // It only hands due jobs on, so it may run above the workers it feeds.
    SetOsPriority(OsPriority::AboveNormal);
    if (desc.onThreadStart)
        desc.onThreadStart(ThreadRole::Timer, 0);
    std::unique_lock lock(timerMutex);
    for (;;) {
        std::vector<Job*> ready, dropped;
        const bool stop = stopping.load();
        if (timerPurge || stop) {
            timerPurge = false;
            std::vector<Timed> kept;
            for (auto& timed : timers) {
                if (stop || timed.job.scope->StopRequested())
                    dropped.push_back(new Job(std::move(timed.job)));
                else
                    kept.push_back(std::move(timed));
            }
            timers = std::move(kept);
            std::make_heap(timers.begin(), timers.end(), Later);
        }
        const auto now = std::chrono::steady_clock::now();
        while (!timers.empty() && timers.front().due <= now) {
            std::pop_heap(timers.begin(), timers.end(), Later);
            ready.push_back(new Job(std::move(timers.back().job)));
            timers.pop_back();
        }
        if (!ready.empty() || !dropped.empty()) {
            lock.unlock();
            // A dropped job runs as cancelled here: its scope is stopped, so only its captures go.
            for (Job* job : dropped) {
                std::unique_ptr<Job> owned(job);
                Execute(*owned);
            }
            for (Job* job : ready)
                Route(job);
            lock.lock();
            continue;
        }
        if (stop)
            return;
        if (timers.empty())
            timerWake.wait(lock);
        else
            timerWake.wait_until(lock, timers.front().due);
    }
}

void TbbScheduler::State::Execute(Job& a_job) {
    auto& row = rows[RowOf(a_job.cls)];
    row.queued.fetch_sub(1, std::memory_order_relaxed);
    row.active.fetch_add(1, std::memory_order_relaxed);
    auto scope = std::move(a_job.scope);
    std::exception_ptr error;
    const bool wasCancelled = scope->StopRequested();
    if (!wasCancelled) {
        const auto* previousScheduler = std::exchange(t_scheduler, this);
        const auto previousClass = std::exchange(t_class, a_job.cls);
        try {
            a_job.task({[scope] { return scope->StopRequested(); }});
        } catch (...) {
            error = std::current_exception();
        }
        t_scheduler = previousScheduler;
        t_class = previousClass;
    }
    // Release captured resources before signalling completion, even when the job never started.
    a_job.task = {};
    row.active.fetch_sub(1, std::memory_order_relaxed);
    if (error) {
        failed.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(scope->failureMutex);
        if (!scope->failure)
            scope->failure = error;
    } else if (wasCancelled) {
        cancelled.fetch_add(1, std::memory_order_relaxed);
    } else {
        completed.fetch_add(1, std::memory_order_relaxed);
    }
    if (scope->pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
        scope->pending.notify_all();
    if (inflight.fetch_sub(1) == 1) {
        inflight.notify_all();
        if (stopping.load()) {
            // The lanes' threads leave once nothing is in flight.
            WakeAll(blocking);
            WakeAll(hosts);
        }
    }
}

bool TbbScheduler::State::Accept(const Scope& a_scope, std::uint32_t a_class, std::chrono::steady_clock::duration a_delay, Task a_task, bool a_first) {
    const auto own = std::dynamic_pointer_cast<SchedulerScope>(a_scope);
    const auto now = std::chrono::steady_clock::now();
    if (!own || own->owner.get() != this || !a_task || own->cancelled.load() ||
        a_delay > std::chrono::steady_clock::time_point::max() - now) {
        rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Counted before the stop check, so Shutdown's wait for zero also covers a dispatch that races it.
    inflight.fetch_add(1);
    if (stopping.load()) {
        if (inflight.fetch_sub(1) == 1)
            inflight.notify_all();
        rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Counted before the job is handed on, because a worker may finish it before this returns.
    own->pending.fetch_add(1, std::memory_order_acq_rel);
    accepted.fetch_add(1, std::memory_order_relaxed);
    auto& row = rows[RowOf(a_class)];
    RaiseTo(row.highWater, row.queued.fetch_add(1, std::memory_order_relaxed) + 1);
    if (a_delay > std::chrono::steady_clock::duration::zero()) {
        {
            std::lock_guard lock(timerMutex);
            timers.push_back({now + a_delay, timerSequence++, {own, std::move(a_task), a_class}});
            std::push_heap(timers.begin(), timers.end(), Later);
        }
        timerWake.notify_one();
        return true;
    }
    Route(new Job{own, std::move(a_task), a_class, a_first});
    return true;
}

unsigned TbbScheduler::DefaultWorkers(unsigned a_hotThreads) {
    const int cpus = tbb::info::default_concurrency();
    return cpus > static_cast<int>(a_hotThreads) ? static_cast<unsigned>(cpus) - a_hotThreads : 1u;
}

TbbScheduler::TbbScheduler(Desc a_desc) : state(std::make_shared<State>(std::move(a_desc))) {
    state->StartThreads();
}

TbbScheduler::~TbbScheduler() { Shutdown(); }

Scope TbbScheduler::CreateScope(std::string_view) {
    return std::make_shared<State::SchedulerScope>(state);
}

bool TbbScheduler::Dispatch(const Scope& a_scope, TaskClass a_class, TaskDispatch, std::string_view a_name, Task a_task, TaskTraceMetadata) {
    return DispatchAfter(a_scope, {}, a_class, a_name, std::move(a_task));
}

bool TbbScheduler::DispatchAfter(const Scope& a_scope, std::chrono::steady_clock::duration a_delay, TaskClass a_class, std::string_view,
    Task a_task) {
    if (a_class.lane != 0 || a_class.domain >= kDomains) {
        state->rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return state->Accept(a_scope, a_class.domain, a_delay, std::move(a_task));
}

bool TbbScheduler::DispatchFrameCritical(const Scope& a_scope, std::string_view, Task a_task) {
    return state->Accept(a_scope, kFrameCritical, {}, std::move(a_task));
}

bool TbbScheduler::DispatchHostJob(const Scope& a_scope, std::string_view, Task a_task, HostOrder a_order) {
    if (!state->desc.hostThreads) {
        state->rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return state->Accept(a_scope, kHostJob, {}, std::move(a_task), a_order == HostOrder::First);
}

void TbbScheduler::ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain,
    const std::function<void(std::size_t, std::size_t)>& a_body) {
    if (!a_count)
        return;
    auto& entry = state->Entry(a_name);
    entry.calls.fetch_add(1, std::memory_order_relaxed);
    const std::size_t grain = (std::max)(a_grain, std::size_t(1));
    const std::size_t chunks = (a_count + grain - 1) / grain;
    entry.chunks.fetch_add(chunks, std::memory_order_relaxed);
    if (chunks == 1) {
        a_body(0, a_count);
        return;
    }
    const auto caller = std::this_thread::get_id();
    std::atomic<std::uint64_t> helperChunks{0};
    // When the caller finished its last chunk. Written and read by the caller only.
    std::chrono::steady_clock::time_point callerDone{};
    std::mutex errorMutex;
    std::exception_ptr error;
    const auto run = [&] {
        // Isolated, so a thread waiting in it takes only this call's chunks. One range of one chunk per body call: the
        // simple partitioner splits down to the grain of 1, so the chunk boundaries are exact.
        tbb::this_task_arena::isolate([&] {
            tbb::parallel_for(tbb::blocked_range<std::size_t>(0, chunks, 1), [&](const tbb::blocked_range<std::size_t>& a_range) {
                for (std::size_t chunk = a_range.begin(); chunk != a_range.end(); ++chunk) {
                    try {
                        a_body(chunk * grain, (std::min)(a_count, (chunk + 1) * grain));
                    } catch (...) {
                        std::lock_guard lock(errorMutex);
                        if (!error)
                            error = std::current_exception();
                    }
                }
                if (std::this_thread::get_id() == caller)
                    callerDone = std::chrono::steady_clock::now();
                else
                    helperChunks.fetch_add(a_range.size(), std::memory_order_relaxed);
            }, tbb::simple_partitioner{});
        });
    };
    // The caller enters the narrowest arena with a thread for each chunk, at its own arena's priority: frame work, or a thread
    // outside every arena, at frame priority; preparation, background and blocking-lane work at normal priority.
    const bool frame = t_arena ? t_arena->frame : !t_blockingLane;
    const auto& arena = state->ParallelArena(frame, chunks);
    const auto* previous = std::exchange(t_arena, &arena);
    arena.arena->execute(run);
    t_arena = previous;
    entry.helperChunks.fetch_add(helperChunks.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (callerDone != std::chrono::steady_clock::time_point{}) {
        if (const std::uint64_t blocked = NanosecondsSince(callerDone); blocked > 0) {
            entry.blocked.fetch_add(1, std::memory_order_relaxed);
            entry.blockedNanoseconds.fetch_add(blocked, std::memory_order_relaxed);
            RaiseTo(entry.maxBlockedNanoseconds, blocked);
        }
    }
    if (error)
        std::rethrow_exception(error);
}

void TbbScheduler::SetBackgroundWide(bool a_wide) { state->backgroundWide.store(a_wide, std::memory_order_relaxed); }

unsigned TbbScheduler::BackgroundLimit() const noexcept {
    return state->backgroundWide.load(std::memory_order_relaxed) ? state->workers : state->backgroundNarrow;
}

unsigned TbbScheduler::Workers() const noexcept { return state->workers; }

unsigned TbbScheduler::Workers(std::uint32_t a_domain) const noexcept {
    switch (a_domain) {
    case Coordinator.domain:
    case Scene.domain:
        return 1;
    case Preparation.domain:
        return state->preparationJobs;
    case Streaming.domain:
        return state->desc.streamingWorkers;
    case Background.domain:
        return BackgroundLimit();
    default:
        return 0;
    }
}

unsigned TbbScheduler::FrameJobs() const noexcept { return state->frameJobs; }

unsigned TbbScheduler::HostJobs() const noexcept { return state->desc.hostThreads; }

std::optional<unsigned> TbbScheduler::CurrentArenaSlot() noexcept {
    const int slot = tbb::this_task_arena::current_thread_index();
    if (!t_arena || slot == tbb::task_arena::not_initialized)
        return std::nullopt;
    return static_cast<unsigned>(slot);
}

bool TbbScheduler::OnSchedulerThread() noexcept { return t_schedulerThread; }

bool TbbScheduler::OnHostThread() noexcept { return t_hostThread; }

std::optional<TaskClass> TbbScheduler::CurrentClass() noexcept {
    if (t_class >= kDomains)
        return std::nullopt;
    return TaskClass{0, t_class};
}

TbbScheduler::Statistics TbbScheduler::GetStatistics() const {
    Statistics stats;
    stats.accepted = state->accepted.load();
    stats.completed = state->completed.load();
    stats.cancelled = state->cancelled.load();
    stats.rejected = state->rejected.load();
    stats.failed = state->failed.load();
    stats.queued.resize(kRows);
    stats.active.resize(kRows);
    stats.highWater.resize(kRows);
    for (std::size_t r = 0; r < kRows; ++r) {
        stats.queued[r] = state->rows[r].queued.load(std::memory_order_relaxed);
        stats.active[r] = state->rows[r].active.load(std::memory_order_relaxed);
        stats.highWater[r] = state->rows[r].highWater.load(std::memory_order_relaxed);
    }
    for (std::size_t b = 0; b < kEnqueueBuckets; ++b)
        stats.externalEnqueues[b] = state->externalEnqueues[b].load(std::memory_order_relaxed);
    stats.maxExternalEnqueueNanoseconds = state->maxExternalEnqueue.load(std::memory_order_relaxed);
    return stats;
}

std::vector<TbbScheduler::ParallelForStatistics> TbbScheduler::GetParallelForStatistics(bool a_takePeaks) const {
    std::vector<ParallelForStatistics> result;
    for (const auto& item : state->parallelFor) {  // safe beside concurrent inserts
        const auto& entry = item.second;
        auto& out = result.emplace_back();
        out.name = entry->name;
        out.calls = entry->calls.load(std::memory_order_relaxed);
        out.chunks = entry->chunks.load(std::memory_order_relaxed);
        out.helperChunks = entry->helperChunks.load(std::memory_order_relaxed);
        out.blocked = entry->blocked.load(std::memory_order_relaxed);
        out.blockedNanoseconds = entry->blockedNanoseconds.load(std::memory_order_relaxed);
        out.maxBlockedNanoseconds = a_takePeaks ? entry->maxBlockedNanoseconds.exchange(0, std::memory_order_relaxed)
                                                : entry->maxBlockedNanoseconds.load(std::memory_order_relaxed);
    }
    return result;
}

void TbbScheduler::Shutdown() {
    if (t_scheduler == state.get())
        throw std::logic_error("a scheduler's shutdown must run outside its jobs");
    std::lock_guard shutdownLock(state->shutdownMutex);
    if (state->shutDown)
        return;
    {
        // Under the timer's lock, so the timer either sees the stop or is already waiting for this wake.
        std::lock_guard lock(state->timerMutex);
        state->stopping.store(true);
    }
    // The timer drops its jobs as cancelled and leaves.
    state->timerWake.notify_one();
    state->timerThread.join();
    // Queued jobs run as cancelled now, since every scope reports stopped.
    for (auto value = state->inflight.load(); value != 0; value = state->inflight.load())
        state->inflight.wait(value);
    State::WakeAll(state->blocking);
    State::WakeAll(state->hosts);
    for (auto* lane : {&state->blocking, &state->hosts})
        for (auto& thread : lane->threads)
            thread.join();
    state->observers.clear();
    for (auto& arena : state->arenas)
        arena->terminate();
    state->control.reset();
    state->shutDown = true;
}

} // namespace org::async
