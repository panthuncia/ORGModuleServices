// TbbScheduler: the job classes' queues and runners, two strands, the blocking lane, the host threads, the timer thread,
// scopes and ParallelFor.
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

// An arena of the scheduler, and whether it is frame work (its ParallelFors then run at high priority). A job class's
// runner arena has one worker slot and knows its index among its class's runner arenas.
struct ArenaInfo {
    tbb::task_arena* arena = nullptr;
    bool frame = false;
    bool runner = false;
    unsigned slot = 0;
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
// A host thread running a Preparation job: its ParallelFors run at normal priority.
thread_local bool t_hostPreparation = false;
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

std::uint64_t NanosecondsBetween(std::chrono::steady_clock::time_point a_start, std::chrono::steady_clock::time_point a_end) {
    return a_end > a_start ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(a_end - a_start).count()) : 0;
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
        std::chrono::steady_clock::time_point routed{};  // when it was handed on to run (a delayed job: when it was due)
    };
    struct Timed {
        std::chrono::steady_clock::time_point due;
        std::uint64_t sequence = 0;
        Job job;
    };
    static bool Later(const Timed& a, const Timed& b) { return a.due == b.due ? a.sequence > b.sequence : a.due > b.due; }

    struct Row {
        std::atomic<std::size_t> queued{0}, active{0}, highWater{0};
        // Handed on to run and not started: queued less the delayed jobs.
        std::atomic<std::size_t> ready{0};
        std::atomic<std::uint64_t> runs{0}, runNanoseconds{0}, waitNanoseconds{0}, maxWaitNanoseconds{0}, runnerStarts{0};
    };

    // One job at a time, in push order, in an arena of its own with one slot. The first push of an idle strand starts a
    // drain, which runs every queued job and ends when the queue is empty.
    struct Strand {
        ArenaInfo arena;
        std::mutex mutex;
        std::deque<Job*> queue;
        bool draining = false;
    };

    // A job class's FIFO queue and its runners. A runner is a task in one of the class's arenas, each of one worker slot: it
    // runs one queued job and enqueues itself again while more jobs wait than the other runners are about to take. A dispatch
    // starts a runner only when the waiting jobs outnumber the runners about to take one, and below the class's limit, so
    // oneTBB calls in one worker per runner (an arena that gets work while idle calls in every one of its slots). The one
    // FIFO also keeps jobs in dispatch order, which oneTBB's own queue does not promise.
    struct Pool {
        std::mutex* mutex = nullptr;  // the Preparation pool shares the host threads' lock: they take its jobs too
        std::deque<Job*> jobs;
        std::vector<const ArenaInfo*> lanes;
        std::vector<unsigned> freeLanes;  // lanes without a runner
        unsigned runners = 0;              // started and not ended
        unsigned waiting = 0;              // runners not holding a job: enqueued, or between two jobs
        unsigned unstarted = 0;            // of those, enqueued and not started by a worker yet
        std::uint32_t cls = kNoClass;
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
    // Host threads that may run Preparation jobs at once.
    unsigned hostPreparationLimit = 0;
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
    std::mutex frameMutex, backgroundMutex;
    Pool framePool, preparationPool, backgroundPool;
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
    // Under hosts.mutex: host threads waiting for work, those called for a Preparation job and not yet up, and those running one.
    unsigned hostsIdle = 0, hostsCalled = 0, hostsInPreparation = 0;

    // Occupancy, read by the sampler: workers in a job or a loop's chunk, runners enqueued that no worker has started yet, and
    // host threads idle, in host jobs and in Preparation jobs.
    std::atomic<unsigned> workersBusy{0}, runnersUnstarted{0}, hostsIdleNow{0}, hostsInHostJobs{0}, hostsInPreparationNow{0};
    std::atomic<std::uint64_t> workerBusyNanoseconds{0}, hostJobNanoseconds{0}, hostPreparationJobs{0}, hostPreparationNanoseconds{0};
    struct OccupancyCounters {
        std::atomic<std::uint64_t> samples{0}, hostJobsWaitWorkerIdle{0}, jobsWaitWorkerIdle{0}, preparationWaitsHostIdle{0};
        std::atomic<std::uint64_t> workersBusy{0}, hostsInHostJobs{0}, hostsInPreparation{0}, jobsWaiting{0}, hostJobsWaiting{0};
    } occupancy;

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
        // Each runner calls in one worker, so a class's limit caps how many workers a burst of small jobs wakes.
        frameJobs = (std::max)(2u, workers / 4);
        preparationJobs = (std::max)(2u, workers / 2);
        backgroundNarrow = (std::max)(1u, workers / 4);
        frameJobs = (std::min)(frameJobs, workers);
        preparationJobs = (std::min)(preparationJobs, workers);
        // oneTBB counts the thread that would call into it as one of the threads it allows.
        control = std::make_unique<tbb::global_control>(tbb::global_control::max_allowed_parallelism, workers + 1);
        using priority = tbb::task_arena::priority;
        MakePool(framePool, frameMutex, kFrameCritical, frameJobs, priority::high, true, OsPriority::Normal);
        MakePool(preparationPool, hosts.mutex, Preparation.domain, preparationJobs, priority::normal, false, OsPriority::Normal);
        MakePool(backgroundPool, backgroundMutex, Background.domain, workers, priority::low, false, OsPriority::BelowNormal);
        if (desc.hostThreads)
            hostPreparationLimit = desc.hostThreads > desc.hostThreadsKeptFree ? desc.hostThreads - desc.hostThreadsKeptFree : 1u;
        for (auto& strand : strands)
            strand.arena = MakeArena(1, 0, priority::high, true, OsPriority::Normal);
        // MakeArena hands out references into infos, whose elements never move.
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
    const ArenaInfo& MakeArena(unsigned a_workers, unsigned a_entering, tbb::task_arena::priority a_priority, bool a_frame, OsPriority a_os,
        bool a_runner = false, unsigned a_slot = 0) {
        auto& arena = arenas.emplace_back(std::make_unique<tbb::task_arena>(static_cast<int>(a_workers + a_entering), a_entering,
            a_priority, tbb::task_arena::leave_policy::fast));
        arena->initialize();
        auto* info = new ArenaInfo{arena.get(), a_frame, a_runner, a_slot};
        infos.emplace_back(info);
        observers.push_back(std::make_unique<Observer>(*info, *this, a_os));
        return *info;
    }

    // A job class's pool, with a_lanes runner arenas of one worker slot each.
    void MakePool(Pool& a_pool, std::mutex& a_mutex, std::uint32_t a_class, unsigned a_lanes, tbb::task_arena::priority a_priority, bool a_frame,
        OsPriority a_os) {
        a_pool.mutex = &a_mutex;
        a_pool.cls = a_class;
        for (unsigned i = 0; i < a_lanes; ++i)
            a_pool.lanes.push_back(&MakeArena(1, 0, a_priority, a_frame, a_os, true, i));
        for (unsigned i = a_lanes; i-- > 0;)
            a_pool.freeLanes.push_back(i);  // lane 0 is taken first
    }

    // How many runners a pool may have at once.
    unsigned Limit(const Pool& a_pool) const {
        if (&a_pool == &backgroundPool)
            return backgroundWide.load(std::memory_order_relaxed) ? workers : backgroundNarrow;
        return static_cast<unsigned>(a_pool.lanes.size());
    }
    // The observers keep these; they never move.
    std::vector<std::unique_ptr<ArenaInfo>> infos;

    // The narrowest ParallelFor arena with a worker for each chunk but the caller's, at a_frame's priority.
    // It has at most a_maxWorkers (at least 1) workers: the first arena has one.
    const ArenaInfo& ParallelArena(bool a_frame, std::size_t a_chunks, unsigned a_maxWorkers) const {
        std::size_t i = 0;
        while (i + 1 < parallelWorkers.size() && parallelWorkers[i] + 1 < a_chunks && parallelWorkers[i + 1] <= a_maxWorkers)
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
    }

    void StartThreads() {
        for (unsigned i = 0; i < desc.streamingWorkers; ++i)
            blocking.threads.emplace_back([this, i] { RunBlocking(i); });
        for (unsigned i = 0; i < desc.hostThreads; ++i)
            hosts.threads.emplace_back([this, i] { RunHost(i); });
        timerThread = std::thread([this] { RunTimer(); });
    }

    ParallelForEntry& Entry(std::string_view a_name) {
        if (const auto found = parallelFor.find(a_name); found != parallelFor.end())
            return *found->second;
        auto entry = std::make_unique<ParallelForEntry>();
        entry->name = a_name;
        return *parallelFor.emplace(std::string(a_name), std::move(entry)).first->second;  // a racing insert of the name wins
    }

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
        workersBusy.fetch_add(1, std::memory_order_relaxed);
        const auto start = std::chrono::steady_clock::now();
        tbb::this_task_arena::isolate([&] { Execute(*owned); });
        workerBusyNanoseconds.fetch_add(NanosecondsSince(start), std::memory_order_relaxed);
        workersBusy.fetch_sub(1, std::memory_order_relaxed);
    }

    // Under a_pool's lock: starts runners while more jobs wait than runners are about to take one, up to the pool's limit.
    // Preparation jobs go to an idle host thread first when no worker is free: a worker busy in another class, or every one
    // with a runner not yet started, would leave the job waiting while the host thread idles. Returns the lanes to enqueue a
    // runner into (after the lock) and how many host threads it called.
    struct Cover {
        std::array<unsigned, 8> lanes{};
        unsigned count = 0;
        unsigned callHosts = 0;
    };
    Cover CoverJobs(Pool& a_pool) {
        Cover cover;
        const bool preparation = &a_pool == &preparationPool;
        for (;;) {
            const std::size_t taking = a_pool.waiting + (preparation ? hostsCalled : 0u);
            if (a_pool.jobs.size() <= taking || cover.count == cover.lanes.size())
                return cover;
            const unsigned busy = workersBusy.load(std::memory_order_relaxed) + runnersUnstarted.load(std::memory_order_relaxed);
            const bool workerFree = busy < workers;
            const bool hostFree = preparation && hostsIdle > hostsCalled && hostsInPreparation + hostsCalled < hostPreparationLimit;
            if (hostFree && (!workerFree || a_pool.runners >= Limit(a_pool))) {
                ++hostsCalled;
                ++cover.callHosts;
                continue;
            }
            if (a_pool.runners >= Limit(a_pool) || a_pool.freeLanes.empty())
                return cover;
            ++a_pool.runners;
            ++a_pool.waiting;
            ++a_pool.unstarted;
            runnersUnstarted.fetch_add(1, std::memory_order_relaxed);
            rows[a_pool.cls].runnerStarts.fetch_add(1, std::memory_order_relaxed);
            cover.lanes[cover.count++] = a_pool.freeLanes.back();
            a_pool.freeLanes.pop_back();
        }
    }

    // After a_pool's lock: enqueues the runners CoverJobs started and wakes a host thread it called.
    void Start(Pool& a_pool, const Cover& a_cover) {
        for (unsigned i = 0; i < a_cover.count; ++i)
            EnqueueRunner(a_pool, a_cover.lanes[i], true);
        for (unsigned i = 0; i < a_cover.callHosts; ++i)
            hosts.wake.notify_one();
    }

    void EnqueueRunner(Pool& a_pool, unsigned a_lane, bool a_unstarted) {
        Enqueue(*a_pool.lanes[a_lane], [self = shared_from_this(), pool = &a_pool, a_lane, a_unstarted] { self->RunRunner(*pool, a_lane, a_unstarted); });
    }

    void PushPool(Pool& a_pool, Job* a_job) {
        Cover cover;
        {
            std::lock_guard lock(*a_pool.mutex);
            a_pool.jobs.push_back(a_job);
            cover = CoverJobs(a_pool);
        }
        Start(a_pool, cover);
    }

    // One runner's turn: takes the oldest job, runs it, and enqueues itself again while more jobs wait than the other runners
    // are about to take (and the pool is within its limit), else ends. Enqueueing itself again keeps its arena from going idle,
    // so the same worker goes on unless oneTBB calls it to a higher-priority arena first.
    void RunRunner(Pool& a_pool, unsigned a_lane, bool a_unstarted) {
        if (a_unstarted)
            runnersUnstarted.fetch_sub(1, std::memory_order_relaxed);
        Job* job = nullptr;
        {
            std::lock_guard lock(*a_pool.mutex);
            --a_pool.waiting;
            if (a_unstarted)
                --a_pool.unstarted;
            if (a_pool.jobs.empty()) {
                EndRunner(a_pool, a_lane);
                return;
            }
            job = a_pool.jobs.front();
            a_pool.jobs.pop_front();
        }
        RunIsolated(job);
        Cover cover;
        bool again = false;
        {
            std::lock_guard lock(*a_pool.mutex);
            const std::size_t taking = a_pool.waiting + (&a_pool == &preparationPool ? hostsCalled : 0u);
            if (a_pool.jobs.size() > taking && a_pool.runners <= Limit(a_pool)) {
                ++a_pool.waiting;
                again = true;
            } else {
                EndRunner(a_pool, a_lane);
                cover = CoverJobs(a_pool);
            }
        }
        if (again)
            EnqueueRunner(a_pool, a_lane, false);
        Start(a_pool, cover);
    }

    // Under a_pool's lock.
    static void EndRunner(Pool& a_pool, unsigned a_lane) {
        --a_pool.runners;
        a_pool.freeLanes.push_back(a_lane);
    }

    // Where a due job goes.
    void Route(Job* a_job) {
        a_job->routed = std::chrono::steady_clock::now();
        if (desc.sampleOccupancy)
            rows[a_job->cls].ready.fetch_add(1, std::memory_order_relaxed);
        switch (a_job->cls) {
        case Coordinator.domain:
        case Scene.domain:
            PushStrand(strands[a_job->cls == Coordinator.domain ? 0 : 1], a_job);
            return;
        case Preparation.domain:
            PushPool(preparationPool, a_job);
            return;
        case Background.domain:
            PushPool(backgroundPool, a_job);
            return;
        case Streaming.domain:
            Push(blocking, a_job);
            return;
        case kHostJob:
            Push(hosts, a_job, a_job->first);
            return;
        default:  // frame-critical
            PushPool(framePool, a_job);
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

    // A blocking-lane thread, at the lowest priority.
    void RunBlocking(unsigned a_index) {
        t_schedulerThread = true;
        t_blockingLane = true;
        NameThread(desc.namePrefix + " blocking worker " + std::to_string(a_index));
        {
            std::lock_guard lock(blocking.mutex);  // Shutdown raises the priority under it, for good
            if (!stopping.load())
                SetOsPriority(OsPriority::Lowest);
        }
        for (;;) {
            Job* job = nullptr;
            {
                std::unique_lock lock(blocking.mutex);
                blocking.wake.wait(lock, [&] { return !blocking.queue.empty() || (stopping.load() && inflight.load() == 0); });
                if (blocking.queue.empty())
                    return;
                job = blocking.queue.front();
                blocking.queue.pop_front();
            }
            std::unique_ptr<Job> owned(job);
            Execute(*owned);
        }
    }

    // A host thread, at normal priority: host jobs first, in push order; while none wait, a Preparation job that it was called
    // for or that no runner is about to take, within hostPreparationLimit. It runs Preparation jobs outside every arena, so
    // they get no arena slot.
    void RunHost(unsigned a_index) {
        t_schedulerThread = true;
        t_hostThread = true;
        NameThread(desc.namePrefix + " host worker " + std::to_string(a_index));
        SetOsPriority(OsPriority::Normal);
        Pool& pool = preparationPool;
        for (;;) {
            Job* job = nullptr;
            bool preparation = false;
            Cover cover;
            {
                std::unique_lock lock(hosts.mutex);
                for (;;) {
                    if (!hosts.queue.empty()) {
                        job = hosts.queue.front();
                        hosts.queue.pop_front();
                        // Calls for Preparation jobs that no idle host thread is left to take go to runners.
                        if (hostsCalled > hostsIdle) {
                            hostsCalled = hostsIdle;
                            cover = CoverJobs(pool);
                        }
                        break;
                    }
                    if (hostsCalled > pool.jobs.size())
                        hostsCalled = static_cast<unsigned>(pool.jobs.size());  // runners took the jobs the calls were for
                    // A job whose runner no worker has started yet is the host thread's to take: the workers may all be held
                    // (by Background jobs that wait for this one, say). The runner then finds nothing and ends.
                    const bool uncovered = pool.jobs.size() > pool.waiting - pool.unstarted + hostsCalled;
                    if (hostsCalled > 0 || (uncovered && hostsInPreparation + hostsCalled < hostPreparationLimit)) {
                        if (hostsCalled > 0)
                            --hostsCalled;
                        job = pool.jobs.front();
                        pool.jobs.pop_front();
                        ++hostsInPreparation;
                        preparation = true;
                        break;
                    }
                    if (stopping.load() && inflight.load() == 0)
                        return;
                    ++hostsIdle;
                    if (desc.sampleOccupancy)
                        hostsIdleNow.store(hostsIdle, std::memory_order_relaxed);
                    hosts.wake.wait(lock);
                    --hostsIdle;
                    if (desc.sampleOccupancy)
                        hostsIdleNow.store(hostsIdle, std::memory_order_relaxed);
                }
            }
            Start(pool, cover);
            std::unique_ptr<Job> owned(job);
            const auto start = std::chrono::steady_clock::now();
            const bool sample = desc.sampleOccupancy;
            if (preparation) {
                if (sample)
                    hostsInPreparationNow.fetch_add(1, std::memory_order_relaxed);
                t_hostPreparation = true;
                Execute(*owned);
                t_hostPreparation = false;
                if (sample)
                    hostsInPreparationNow.fetch_sub(1, std::memory_order_relaxed);
                hostPreparationJobs.fetch_add(1, std::memory_order_relaxed);
                hostPreparationNanoseconds.fetch_add(NanosecondsSince(start), std::memory_order_relaxed);
                std::lock_guard lock(hosts.mutex);
                --hostsInPreparation;
            } else {
                if (sample)
                    hostsInHostJobs.fetch_add(1, std::memory_order_relaxed);
                Execute(*owned);
                if (sample)
                    hostsInHostJobs.fetch_sub(1, std::memory_order_relaxed);
                hostJobNanoseconds.fetch_add(NanosecondsSince(start), std::memory_order_relaxed);
            }
        }
    }

    void RunTimer();
    void SampleOccupancy();

    void WakeTimer() {
        {
            std::lock_guard lock(timerMutex);
            timerPurge = true;
        }
        timerWake.notify_one();
    }

    void Execute(Job& a_job);
    void LeaveInflight();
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
        if (desc.sampleOccupancy) {
            const auto sampleDue = now + std::chrono::milliseconds(1);
            timerWake.wait_until(lock, timers.empty() ? sampleDue : (std::min)(sampleDue, timers.front().due));
            if (std::chrono::steady_clock::now() >= sampleDue)
                SampleOccupancy();
        } else if (timers.empty()) {
            timerWake.wait(lock);
        } else {
            timerWake.wait_until(lock, timers.front().due);
        }
    }
}

void TbbScheduler::State::SampleOccupancy() {
    const auto load = [](const std::atomic<std::size_t>& a_value) { return static_cast<std::uint64_t>(a_value.load(std::memory_order_relaxed)); };
    const std::uint64_t jobsWaiting = load(rows[kFrameCritical].ready) + load(rows[Preparation.domain].ready);
    const std::uint64_t preparationWaiting = load(rows[Preparation.domain].ready);
    const std::uint64_t hostJobsWaiting = load(rows[kHostJob].ready);
    const unsigned busy = workersBusy.load(std::memory_order_relaxed);
    const bool workerIdle = busy < workers;
    const unsigned idleHosts = hostsIdleNow.load(std::memory_order_relaxed);
    const unsigned inPreparation = hostsInPreparationNow.load(std::memory_order_relaxed);
    auto& o = occupancy;
    o.samples.fetch_add(1, std::memory_order_relaxed);
    if (hostJobsWaiting && workerIdle)
        o.hostJobsWaitWorkerIdle.fetch_add(1, std::memory_order_relaxed);
    if (jobsWaiting && workerIdle)
        o.jobsWaitWorkerIdle.fetch_add(1, std::memory_order_relaxed);
    if (preparationWaiting && idleHosts > 0 && inPreparation < hostPreparationLimit)
        o.preparationWaitsHostIdle.fetch_add(1, std::memory_order_relaxed);
    o.workersBusy.fetch_add(busy, std::memory_order_relaxed);
    o.hostsInHostJobs.fetch_add(hostsInHostJobs.load(std::memory_order_relaxed), std::memory_order_relaxed);
    o.hostsInPreparation.fetch_add(inPreparation, std::memory_order_relaxed);
    o.jobsWaiting.fetch_add(jobsWaiting, std::memory_order_relaxed);
    o.hostJobsWaiting.fetch_add(hostJobsWaiting, std::memory_order_relaxed);
}

void TbbScheduler::State::Execute(Job& a_job) {
    auto& row = rows[a_job.cls];
    const auto start = std::chrono::steady_clock::now();
    row.queued.fetch_sub(1, std::memory_order_relaxed);
    if (a_job.routed != std::chrono::steady_clock::time_point{}) {
        if (desc.sampleOccupancy)
            row.ready.fetch_sub(1, std::memory_order_relaxed);
        const std::uint64_t waited = NanosecondsBetween(a_job.routed, start);
        row.waitNanoseconds.fetch_add(waited, std::memory_order_relaxed);
        RaiseTo(row.maxWaitNanoseconds, waited);
    }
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
    row.runs.fetch_add(1, std::memory_order_relaxed);
    row.runNanoseconds.fetch_add(NanosecondsSince(start), std::memory_order_relaxed);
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
    LeaveInflight();
}

void TbbScheduler::State::LeaveInflight() {
    if (inflight.fetch_sub(1) != 1)
        return;
    inflight.notify_all();
    if (stopping.load()) {
        // The lanes' threads leave once nothing is in flight. A refused dispatch counts for a moment too, and a thread that
        // looked in that moment went back to sleep.
        WakeAll(blocking);
        WakeAll(hosts);
    }
}

bool TbbScheduler::State::Accept(const Scope& a_scope, std::uint32_t a_class, std::chrono::steady_clock::duration a_delay, Task a_task, bool a_first) {
    auto own = std::dynamic_pointer_cast<SchedulerScope>(a_scope);
    const auto now = std::chrono::steady_clock::now();
    if (!own || own->owner.get() != this || !a_task || own->cancelled.load() ||
        a_delay > std::chrono::steady_clock::time_point::max() - now) {
        rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Counted before the stop check, so Shutdown's wait for zero also covers a dispatch that races it.
    inflight.fetch_add(1);
    if (stopping.load()) {
        LeaveInflight();
        rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Counted before the job is handed on, because a worker may finish it before this returns.
    own->pending.fetch_add(1, std::memory_order_acq_rel);
    accepted.fetch_add(1, std::memory_order_relaxed);
    auto& row = rows[a_class];
    RaiseTo(row.highWater, row.queued.fetch_add(1, std::memory_order_relaxed) + 1);
    if (a_delay > std::chrono::steady_clock::duration::zero()) {
        Job job{std::move(own), std::move(a_task), a_class};
        bool dropped = false;
        {
            std::lock_guard lock(timerMutex);
            // Again, under the timer's lock: a stop or a cancel since the first check may have purged the timers already.
            dropped = job.scope->StopRequested();
            if (!dropped) {
                timers.push_back({now + a_delay, timerSequence++, std::move(job)});
                std::push_heap(timers.begin(), timers.end(), Later);
            }
        }
        if (dropped)
            Execute(job);  // as cancelled: only its captures go
        else
            timerWake.notify_one();
        return true;
    }
    Route(new Job{std::move(own), std::move(a_task), a_class, a_first});
    return true;
}

unsigned TbbScheduler::DefaultWorkers(unsigned a_hotThreads) {
    const unsigned cpus = ProcessCpus();
    return cpus > a_hotThreads ? cpus - a_hotThreads : 1u;
}

unsigned TbbScheduler::ProcessCpus() {
    return static_cast<unsigned>((std::max)(1, tbb::info::default_concurrency()));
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
    const std::function<void(std::size_t, std::size_t)>& a_body, LoopLimits a_limits) {
    if (!a_count)
        return;
    auto& entry = state->Entry(a_name);
    entry.calls.fetch_add(1, std::memory_order_relaxed);
    // At most a_count, so that no sum below overflows. A larger grain means one chunk anyway.
    const std::size_t grain = std::clamp(a_grain, std::size_t(1), a_count);
    const std::size_t chunks = (a_count - 1) / grain + 1;
    const auto runChunk = [&](std::size_t a_chunk) {
        const std::size_t begin = a_chunk * grain;
        a_body(begin, begin + (std::min)(grain, a_count - begin));
    };
    entry.chunks.fetch_add(chunks, std::memory_order_relaxed);
    if (chunks == 1) {
        a_body(0, a_count);
        return;
    }
    if (!a_limits.maxWorkers) {
        std::exception_ptr first;
        for (std::size_t chunk = 0; chunk < chunks; ++chunk) {
            try {
                runChunk(chunk);
            } catch (...) {
                if (!first)
                    first = std::current_exception();
            }
        }
        if (first)
            std::rethrow_exception(first);
        return;
    }
    const auto caller = std::this_thread::get_id();
    std::atomic<std::uint64_t> helperChunks{0};
    // When the caller finished its last chunk. Written and read by the caller only.
    std::chrono::steady_clock::time_point callerDone{};
    std::mutex errorMutex;
    std::exception_ptr error;
    auto& self = *state;
    const auto run = [&] {
        // Isolated, so a thread waiting in it takes only this call's chunks. One range of one chunk per body call: the
        // simple partitioner splits down to the grain of 1, so the chunk boundaries are exact.
        tbb::this_task_arena::isolate([&] {
            tbb::parallel_for(tbb::blocked_range<std::size_t>(0, chunks, 1), [&](const tbb::blocked_range<std::size_t>& a_range) {
                // A helper is a worker that came for this loop: busy for the occupancy count. The caller is counted by its job.
                const bool helper = std::this_thread::get_id() != caller;
                const auto chunkStart = helper ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                if (helper)
                    self.workersBusy.fetch_add(1, std::memory_order_relaxed);
                for (std::size_t chunk = a_range.begin(); chunk != a_range.end(); ++chunk) {
                    try {
                        runChunk(chunk);
                    } catch (...) {
                        std::lock_guard lock(errorMutex);
                        if (!error)
                            error = std::current_exception();
                    }
                }
                if (!helper) {
                    callerDone = std::chrono::steady_clock::now();
                } else {
                    helperChunks.fetch_add(a_range.size(), std::memory_order_relaxed);
                    self.workerBusyNanoseconds.fetch_add(NanosecondsSince(chunkStart), std::memory_order_relaxed);
                    self.workersBusy.fetch_sub(1, std::memory_order_relaxed);
                }
            }, tbb::simple_partitioner{});
        });
    };
    // The caller enters the narrowest arena with a thread for each chunk, at its own arena's priority: frame work, or a thread
    // outside every arena, at frame priority; preparation (on a host thread too), background and blocking-lane work at normal
    // priority.
    const bool frame = !a_limits.normalPriority && (t_arena ? t_arena->frame : !(t_blockingLane || t_hostPreparation));
    const auto& arena = state->ParallelArena(frame, chunks, a_limits.maxWorkers);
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

void TbbScheduler::SetBackgroundWide(bool a_wide) {
    state->backgroundWide.store(a_wide, std::memory_order_relaxed);
    if (!a_wide)
        return;
    // Runners for the jobs already queued, up to the new limit. CoverJobs starts a few at a time.
    for (;;) {
        State::Cover cover;
        {
            std::lock_guard lock(*state->backgroundPool.mutex);
            cover = state->CoverJobs(state->backgroundPool);
        }
        if (cover.count == 0)
            return;
        state->Start(state->backgroundPool, cover);
    }
}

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
    if (!t_arena)
        return std::nullopt;
    // A runner's arena has one slot; its index among its class's runner arenas tells the class's concurrent jobs apart.
    if (t_arena->runner)
        return t_arena->slot;
    const int slot = tbb::this_task_arena::current_thread_index();
    if (slot == tbb::task_arena::not_initialized)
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
    for (auto* row : {&stats.runs, &stats.runNanoseconds, &stats.waitNanoseconds, &stats.maxWaitNanoseconds, &stats.runnerStarts})
        row->resize(kRows);
    for (std::size_t r = 0; r < kRows; ++r) {
        const auto& row = state->rows[r];
        stats.queued[r] = row.queued.load(std::memory_order_relaxed);
        stats.active[r] = row.active.load(std::memory_order_relaxed);
        stats.highWater[r] = row.highWater.load(std::memory_order_relaxed);
        stats.runs[r] = row.runs.load(std::memory_order_relaxed);
        stats.runNanoseconds[r] = row.runNanoseconds.load(std::memory_order_relaxed);
        stats.waitNanoseconds[r] = row.waitNanoseconds.load(std::memory_order_relaxed);
        stats.maxWaitNanoseconds[r] = row.maxWaitNanoseconds.load(std::memory_order_relaxed);
        stats.runnerStarts[r] = row.runnerStarts.load(std::memory_order_relaxed);
    }
    stats.hostPreparationJobs = state->hostPreparationJobs.load(std::memory_order_relaxed);
    stats.hostPreparationNanoseconds = state->hostPreparationNanoseconds.load(std::memory_order_relaxed);
    stats.workerBusyNanoseconds = state->workerBusyNanoseconds.load(std::memory_order_relaxed);
    stats.hostJobNanoseconds = state->hostJobNanoseconds.load(std::memory_order_relaxed);
    const auto& o = state->occupancy;
    stats.occupancy = {o.samples.load(), o.hostJobsWaitWorkerIdle.load(), o.jobsWaitWorkerIdle.load(), o.preparationWaitsHostIdle.load(),
        o.workersBusy.load(), o.hostsInHostJobs.load(), o.hostsInPreparation.load(), o.jobsWaiting.load(), o.hostJobsWaiting.load()};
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
#ifdef _WIN32
    {
        // Shutdown waits for these threads. At the lowest priority a busy machine may not run them for seconds.
        std::lock_guard lock(state->blocking.mutex);
        for (auto& thread : state->blocking.threads)
            SetThreadPriority(static_cast<HANDLE>(thread.native_handle()), THREAD_PRIORITY_NORMAL);
    }
#endif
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
