// The oneTBB scheduler: classes, strands, timers, scopes, ParallelFor, arenas, the background limit, shutdown and lanes.
#include <ORGModuleServices/Async/Lanes.h>
#include <ORGModuleServices/Async/TbbScheduler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <future>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#endif

using Scheduler = org::async::TbbScheduler;
using namespace std::chrono_literals;

namespace
{
    template <class T>
    T Ready(std::future<T>& future)
    {
        assert(future.wait_for(5s) == std::future_status::ready);
        return future.get();
    }

    // Busy for a_duration: a sleep that short lasts a timer tick on Windows.
    void SpinFor(std::chrono::steady_clock::duration a_duration)
    {
        for (const auto until = std::chrono::steady_clock::now() + a_duration; std::chrono::steady_clock::now() < until;) {}
    }

    template <class Predicate>
    bool Eventually(Predicate a_done)
    {
        for (const auto deadline = std::chrono::steady_clock::now() + 5s; std::chrono::steady_clock::now() < deadline;) {
            if (a_done())
                return true;
            std::this_thread::yield();
        }
        return a_done();
    }

    // Runs a test, naming it first, so a failing assertion's output says which one.
    void Run(const char* a_name, void (*a_test)())
    {
        std::fprintf(stderr, "%s\n", a_name);
        a_test();
    }

    Scheduler::Desc Workers(unsigned a_workers)
    {
        Scheduler::Desc desc;
        desc.workers = a_workers;
        desc.namePrefix = "test";
        return desc;
    }
}

// Every class runs off the caller; an invalid class, a foreign scope and an empty task are refused; a cancelled scope drops
// its queued and delayed jobs and refuses new ones.
void TestClassesAndScopes()
{
    Scheduler scheduler(Workers(2)), foreign(Workers(1));
    const auto scope = scheduler.CreateScope("classes");
    const auto caller = std::this_thread::get_id();
    for (const auto cls : { Scheduler::Coordinator, Scheduler::Preparation, Scheduler::Scene, Scheduler::Streaming, Scheduler::Background }) {
        std::promise<std::pair<std::thread::id, bool>> ran;
        auto result = ran.get_future();
        assert(scheduler.Dispatch(scope, cls, org::async::TaskDispatch::Cpu, "class", [&](const auto&) {
            const auto current = Scheduler::CurrentClass();
            ran.set_value({ std::this_thread::get_id(), current && current->domain == cls.domain && Scheduler::OnSchedulerThread() });
        }));
        const auto [thread, inClass] = Ready(result);
        assert(thread != caller && inClass);
    }
    std::promise<bool> critical;
    auto criticalResult = critical.get_future();
    assert(scheduler.DispatchFrameCritical(scope, "critical", [&](const auto&) { critical.set_value(!Scheduler::CurrentClass() && Scheduler::CurrentArenaSlot().has_value()); }));
    assert(Ready(criticalResult));
    assert(!Scheduler::OnSchedulerThread() && !Scheduler::CurrentClass() && !Scheduler::CurrentArenaSlot());
    assert(!scheduler.Submit(scope, 1, 0, "invalid lane", [](const auto&) {}));
    assert(!scheduler.Submit(scope, 0, 9, "invalid domain", [](const auto&) {}));
    assert(!foreign.Submit(scope, 0, 1, "foreign", [](const auto&) {}));
    assert(!scheduler.Submit(scope, 0, 1, "empty", {}));
    // Hold the Coordinator strand, queue behind it, and delay one job: cancelling drops both.
    std::promise<void> release, held;
    const auto gate = release.get_future().share();
    auto holding = held.get_future();
    assert(scheduler.Submit(scope, 0, 0, "holding", [&](const auto&) {
        held.set_value();
        gate.wait();
    }));
    Ready(holding);
    std::atomic_uint unexpectedlyRun{ 0 };
    assert(scheduler.Submit(scope, 0, 0, "queued", [&](const auto&) { ++unexpectedlyRun; }));
    assert(scheduler.ScheduleAfter(scope, 1h, 0, 1, "timer", [&](const auto&) { ++unexpectedlyRun; }));
    auto waiting = std::async(std::launch::async, [&] { scope->Wait(); });
    assert(waiting.wait_for(10ms) == std::future_status::timeout);
    scope->Cancel();
    assert(!scheduler.Submit(scope, 0, 1, "cancelled", [](const auto&) {}));
    release.set_value();
    Ready(waiting);
    assert(unexpectedlyRun == 0);
    const auto stats = scheduler.GetStatistics();
    assert(stats.queued.size() == Scheduler::kRows && stats.queued[0] == 0 && stats.queued[1] == 0 && stats.highWater[0] >= 1);
    assert(stats.cancelled == 2 && stats.rejected == 4 && stats.failed == 0);
}

// A strand runs its jobs one at a time in dispatch order, and delayed jobs join it when due. A job that throws fails its
// scope; a job cannot wait on its scheduler's scopes.
void TestStrandsAndFailures()
{
    Scheduler scheduler(Workers(4));
    const auto scope = scheduler.CreateScope("ordering");
    for (const auto strand : { Scheduler::Coordinator, Scheduler::Scene }) {
        std::atomic_uint running{ 0 };
        std::atomic_bool overlapped{ false };
        // Dispatched from several threads at once: each thread's jobs keep their order. The strand writes alone.
        std::vector<std::vector<unsigned>> perProducer(3);
        std::vector<std::thread> producers;
        for (unsigned p = 0; p != 3; ++p)
            producers.emplace_back([&, p] {
                for (unsigned i = 0; i != 300; ++i) {
                    const bool accepted = scheduler.Dispatch(scope, strand, org::async::TaskDispatch::Controlled, "ordered", [&, p, i](const auto&) {
                        if (running.fetch_add(1) != 0)
                            overlapped = true;
                        perProducer[p].push_back(i);
                        running.fetch_sub(1);
                    });
                    assert(accepted);
                }
            });
        for (auto& producer : producers)
            producer.join();
        scope->Wait();
        assert(!overlapped.load());
        for (const auto& seen : perProducer) {
            assert(seen.size() == 300);
            for (unsigned i = 0; i != 300; ++i)
                assert(seen[i] == i);
        }
    }
    std::vector<int> timed;  // the Coordinator strand writes alone
    const auto start = std::chrono::steady_clock::now();
    assert(scheduler.ScheduleAfter(scope, 40ms, 0, 0, "later", [&](const auto&) { timed.push_back(2); }));
    assert(scheduler.ScheduleAfter(scope, 20ms, 0, 0, "sooner", [&](const auto&) {
        assert(std::chrono::steady_clock::now() - start >= 20ms);
        timed.push_back(1);
    }));
    assert(scheduler.Submit(scope, 0, 0, "now", [&](const auto&) { timed.push_back(0); }));
    scope->Wait();
    assert((timed == std::vector<int>{ 0, 1, 2 }));
    assert(scheduler.Submit(scope, 0, 1, "reject worker wait", [scope](const auto&) {
        bool rejected = false;
        try { scope->Wait(); } catch (const std::logic_error&) { rejected = true; }
        assert(rejected);
    }));
    scope->Wait();
    const auto broken = scheduler.CreateScope("failure");
    assert(scheduler.SubmitCpu(broken, 0, 1, "throws", [](const auto&) { throw std::runtime_error("expected"); }));
    bool failed = false;
    try { broken->Wait(); } catch (const std::runtime_error&) { failed = true; }
    assert(failed && scheduler.GetStatistics().failed == 1);
    assert(scheduler.Submit(scope, 0, 0, "survives", [](const auto&) {}));
    scope->Wait();
}

// Shutdown drops the delayed jobs as cancelled off the caller, later dispatches are refused, and a saved cancellation query
// reports the stop.
void TestShutdown()
{
    struct Retained
    {
        std::promise<std::thread::id>* destroyed;
        ~Retained() { destroyed->set_value(std::this_thread::get_id()); }
    };
    std::function<bool()> savedCancellation;
    org::async::Scope retainedScope;
    std::promise<std::thread::id> destroyed;
    auto destruction = destroyed.get_future();
    const auto caller = std::this_thread::get_id();
    {
        Scheduler scheduler(Workers(2));
        retainedScope = scheduler.CreateScope("retained");
        assert(scheduler.Submit(retainedScope, 0, 0, "query", [&](const auto& context) { savedCancellation = context.stopRequested; }));
        retainedScope->Wait();
        assert(savedCancellation && !savedCancellation());
        auto owner = std::make_shared<Retained>();
        owner->destroyed = &destroyed;
        assert(scheduler.ScheduleAfter(retainedScope, 1h, 0, 3, "retained timer", [owner](const auto&) { assert(false); }));
        owner.reset();
        scheduler.Shutdown();
        assert(Ready(destruction) != caller);
        assert(savedCancellation());
        assert(!scheduler.Submit(retainedScope, 0, 0, "stopped", [](const auto&) {}));
        scheduler.Shutdown();
    }
    assert(savedCancellation());
    retainedScope->CancelAndWait();
}

// Every index once, in exact chunks, across several threads, from inside a job and from outside every arena; a throwing
// chunk leaves the others to run and reaches the caller.
void TestParallelFor()
{
    Scheduler scheduler(Workers(4));
    const std::size_t count = 100000;
    std::vector<std::atomic_uint> hits(count);
    std::mutex threadsMutex;
    std::set<std::thread::id> threads;
    std::promise<void> finished;
    auto result = finished.get_future();
    const auto scope = scheduler.CreateScope("parallel for");
    assert(scheduler.Submit(scope, 0, 0, "coordinator", [&](const auto&) {
        scheduler.ParallelFor("test", count, 64, [&](std::size_t a_begin, std::size_t a_end) {
            for (std::size_t i = a_begin; i < a_end; ++i)
                hits[i].fetch_add(1);
            SpinFor(std::chrono::microseconds(20));
            std::lock_guard lock(threadsMutex);
            threads.insert(std::this_thread::get_id());
        });
        finished.set_value();
    }));
    Ready(result);
    for (const auto& hit : hits)
        assert(hit.load() == 1);
    assert(threads.size() > 1);
    // From outside every arena: the caller takes part.
    std::atomic_bool callerRan{ false };
    const auto self = std::this_thread::get_id();
    scheduler.ParallelFor("outside", 64, 1, [&](std::size_t, std::size_t) {
        if (std::this_thread::get_id() == self)
            callerRan = true;
        SpinFor(std::chrono::microseconds(50));
    });
    assert(callerRan.load());
    scheduler.ParallelFor("empty", 0, 16, [](std::size_t, std::size_t) { assert(false); });
    std::size_t single = 0;
    scheduler.ParallelFor("single", 10, 16, [&](std::size_t a_begin, std::size_t a_end) { single += a_end - a_begin; });
    assert(single == 10);
    std::atomic_uint ran{ 0 };
    bool threw = false;
    try {
        scheduler.ParallelFor("throws", 1000, 10, [&](std::size_t a_begin, std::size_t) {
            ran.fetch_add(1);
            if (a_begin == 500)
                throw std::runtime_error("chunk");
        });
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw && ran.load() == 100);
    // Every size and grain: chunks [k * grain, min(count, (k + 1) * grain)), each index once.
    for (const std::size_t n : { 1, 2, 3, 7, 63, 64, 65, 127, 1000, 4097 })
        for (const std::size_t grain : { 0, 1, 2, 3, 16, 64, 1000, 5000 }) {
            const std::size_t step = grain ? grain : 1;
            std::vector<std::atomic_uint> covered(n);
            std::atomic_bool aligned{ true };
            scheduler.ParallelFor("coverage", n, grain, [&](std::size_t a_begin, std::size_t a_end) {
                if (a_begin % step || a_end != (std::min)(n, a_begin + step))
                    aligned = false;
                for (std::size_t i = a_begin; i < a_end; ++i)
                    covered[i].fetch_add(1);
            });
            assert(aligned.load());
            for (const auto& hit : covered)
                assert(hit.load() == 1);
        }
    // Counts and grains whose sums do not fit: "all in one chunk" is often written as the largest grain.
    constexpr std::size_t kLargest = (std::numeric_limits<std::size_t>::max)();
    std::size_t whole = 0;
    scheduler.ParallelFor("largest grain", 10, kLargest, [&](std::size_t a_begin, std::size_t a_end) { whole += a_end - a_begin; });
    assert(whole == 10);
    std::atomic_uint halves{ 0 }, wrong{ 0 };
    scheduler.ParallelFor("largest count", kLargest, kLargest / 2 + 1, [&](std::size_t a_begin, std::size_t a_end) {
        ++halves;
        if (!(a_begin == 0 && a_end == kLargest / 2 + 1) && !(a_begin == kLargest / 2 + 1 && a_end == kLargest))
            ++wrong;
    });
    assert(halves == 2 && wrong == 0);
    for (const auto& stats : scheduler.GetParallelForStatistics()) {
        if (stats.name == "coverage")
            assert(stats.calls == 10 * 8);
        if (stats.name == "test")
            assert(stats.chunks == (count + 63) / 64 && stats.helperChunks > 0);
    }
}

// A loop with limits runs on no more threads than they allow, and still runs every chunk.
void TestParallelForLimits()
{
    Scheduler scheduler(Workers(6));
    for (const unsigned workers : { 0u, 1u, 3u }) {
        std::atomic<unsigned> now{ 0 }, most{ 0 };
        std::atomic<std::size_t> ran{ 0 };
        const auto caller = std::this_thread::get_id();
        scheduler.ParallelFor("limited", 200, 1, [&](std::size_t a_begin, std::size_t a_end) {
            if (!workers)
                assert(std::this_thread::get_id() == caller);
            const unsigned running = ++now;
            for (unsigned seen = most.load(); running > seen && !most.compare_exchange_weak(seen, running);) {}
            SpinFor(std::chrono::microseconds(50));
            ran += a_end - a_begin;
            --now;
        }, { .normalPriority = true, .maxWorkers = workers });
        assert(ran == 200);
        assert(most <= workers + 1);
    }
    std::size_t chunks = 0;
    bool thrown = false;
    try {
        scheduler.ParallelFor("limited throws", 10, 1, [&](std::size_t a_begin, std::size_t) {
            ++chunks;
            if (a_begin == 3)
                throw std::runtime_error("chunk");
        }, { .maxWorkers = 0 });
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    assert(thrown && chunks == 10);
}

// A job waiting inside its ParallelFor takes only that call's chunks, never another queued job.
void TestParallelForIsolation()
{
    Scheduler scheduler(Workers(1));
    const auto scope = scheduler.CreateScope("isolation");
    std::atomic_bool otherRan{ false }, otherDuringLoop{ false }, inLoop{ false };
    assert(scheduler.SubmitCpu(scope, 0, 1, "outer", [&](const org::async::TaskContext&) {
        const bool accepted = scheduler.SubmitCpu(scope, 0, 1, "other", [&](const org::async::TaskContext&) {
            otherRan = true;
            if (inLoop.load())
                otherDuringLoop = true;
        });
        assert(accepted);
        inLoop = true;
        scheduler.ParallelFor("isolated", 32, 1, [&](std::size_t, std::size_t) { SpinFor(std::chrono::microseconds(200)); });
        inLoop = false;
    }));
    scope->Wait();
    assert(otherRan.load() && !otherDuringLoop.load());
}

// A frame-critical job goes ahead of preparation work queued before it once a worker frees.
void TestFrameArenaFirst()
{
    Scheduler scheduler(Workers(1));
    const auto scope = scheduler.CreateScope("priority");
    std::promise<void> release, blocking;
    const auto gate = release.get_future().share();
    auto blocked = blocking.get_future();
    assert(scheduler.SubmitCpu(scope, 0, 1, "blocking", [&](const auto&) {
        blocking.set_value();
        gate.wait();
    }));
    Ready(blocked);
    std::mutex orderMutex;
    std::vector<char> order;
    const auto note = [&](char a_job) {
        std::lock_guard lock(orderMutex);
        order.push_back(a_job);
    };
    assert(scheduler.SubmitCpu(scope, 0, 1, "queued first", [&](const auto&) { note('a'); }));
    assert(scheduler.DispatchFrameCritical(scope, "critical", [&](const auto&) { note('c'); }));
    assert(!scheduler.DispatchFrameCritical(scope, "no task", {}));
    release.set_value();
    scope->Wait();
    assert((order == std::vector<char>{ 'c', 'a' }));
}

// Background jobs: at most a quarter of the workers run at once, every worker for jobs dispatched once widened. Background workers run below
// normal, preparation workers at normal and the blocking lane at the lowest priority.
void TestBackground()
{
    Scheduler scheduler(Workers(8));
    assert(scheduler.BackgroundLimit() == 2 && scheduler.Workers(Scheduler::Background.domain) == 2);
    const auto scope = scheduler.CreateScope("background");
    std::atomic_uint running{ 0 }, peak{ 0 };
    std::atomic_bool release{ false };
    std::atomic_int priority{ 0 };
    const auto job = [&](const auto&) {
        const unsigned now = running.fetch_add(1) + 1;
        for (unsigned seen = peak.load(); now > seen && !peak.compare_exchange_weak(seen, now);) {}
#ifdef _WIN32
        priority = GetThreadPriority(GetCurrentThread());
#endif
        while (!release.load())
            std::this_thread::sleep_for(1ms);
        running.fetch_sub(1);
    };
    for (unsigned i = 0; i != 8; ++i)
        assert(scheduler.Dispatch(scope, Scheduler::Background, org::async::TaskDispatch::Cpu, "long", job));
    assert(Eventually([&] { return running.load() == 2; }));
    std::this_thread::sleep_for(20ms);
    assert(running.load() == 2 && scheduler.GetStatistics().queued[Scheduler::Background.domain] == 6);
    // Widened, the queued jobs and later ones take the other workers too.
    scheduler.SetBackgroundWide(true);
    assert(scheduler.BackgroundLimit() == 8);
    for (unsigned i = 0; i != 6; ++i)
        assert(scheduler.Dispatch(scope, Scheduler::Background, org::async::TaskDispatch::Cpu, "long", job));
    assert(Eventually([&] { return running.load() == 8; }));
    release = true;
    scope->Wait();
    assert(peak.load() == 8);
    scheduler.SetBackgroundWide(false);
    assert(scheduler.BackgroundLimit() == 2);
#ifdef _WIN32
    assert(priority.load() == THREAD_PRIORITY_BELOW_NORMAL);
    std::atomic_int blockingPriority{ 99 }, preparationPriority{ 99 };
    assert(scheduler.Submit(scope, 0, 3, "blocking", [&](const auto&) { blockingPriority = GetThreadPriority(GetCurrentThread()); }));
    assert(scheduler.SubmitCpu(scope, 0, 1, "preparation", [&](const auto&) { preparationPriority = GetThreadPriority(GetCurrentThread()); }));
    scope->Wait();
    assert(blockingPriority.load() == THREAD_PRIORITY_LOWEST && preparationPriority.load() == THREAD_PRIORITY_NORMAL);
#endif
}

// The counts a host sizes pools from, and the frame-critical runner slots.
void TestCounts()
{
    Scheduler scheduler(Workers(5));
    assert(scheduler.Workers() == 5 && scheduler.Workers(Scheduler::Preparation.domain) == 2 && scheduler.FrameJobs() == 2);
    assert(scheduler.Workers(Scheduler::Coordinator.domain) == 1 && scheduler.Workers(Scheduler::Scene.domain) == 1);
    assert(scheduler.Workers(Scheduler::Streaming.domain) == Scheduler::kDefaultStreamingWorkers && scheduler.Workers(9) == 0);
    const auto layout = scheduler.SchedulingLayout();
    assert(layout.domainCount == Scheduler::kDomains && layout.Valid());
    assert(Scheduler::DefaultWorkers(1) >= 1 && Scheduler::DefaultWorkers(1000) == 1);
    const auto scope = scheduler.CreateScope("slots");
    std::atomic_bool inRange{ true };
    for (unsigned i = 0; i != 64; ++i)
        assert(scheduler.DispatchFrameCritical(scope, "slot", [&](const auto&) {
            const auto slot = Scheduler::CurrentArenaSlot();
            if (!slot || *slot >= scheduler.FrameJobs())
                inRange = false;
        }));
    scope->Wait();
    assert(inRange.load());
}

// The host threads: off the caller and outside the arenas, on a fixed set of threads, in push order on one thread; refused
// without any; they come out of the default worker count.
void TestHostJobs()
{
    {
        Scheduler scheduler(Workers(5));
        assert(scheduler.HostJobs() == 0);
        assert(!scheduler.DispatchHostJob(scheduler.CreateScope("none"), "host", [](const auto&) {}));
    }
    {
        Scheduler::Desc desc;
        desc.hotThreads = 1;
        desc.hostThreads = 2;
        Scheduler scheduler(desc);
        const auto free = Scheduler::DefaultWorkers(1);
        assert(scheduler.Workers() == (free > 2 ? free - 2 : 1u));
    }
    auto desc = Workers(5);
    desc.hostThreads = 3;
    Scheduler scheduler(desc);
    assert(scheduler.HostJobs() == 3);
    const auto scope = scheduler.CreateScope("host");
    const auto caller = std::this_thread::get_id();
    std::atomic_bool offCaller{ true }, onHost{ true };
    std::atomic<unsigned> running{ 0 }, peak{ 0 };
    std::mutex threadsMutex;
    std::set<std::thread::id> threads;
    for (unsigned i = 0; i != 64; ++i)
        assert(scheduler.DispatchHostJob(scope, "host", [&](const auto&) {
            if (std::this_thread::get_id() == caller)
                offCaller = false;
            if (!Scheduler::OnHostThread() || !Scheduler::OnSchedulerThread() || Scheduler::CurrentArenaSlot() || Scheduler::CurrentClass())
                onHost = false;
            {
                std::lock_guard lock(threadsMutex);
                threads.insert(std::this_thread::get_id());
            }
            const auto now = running.fetch_add(1) + 1;
            for (auto seen = peak.load(); now > seen && !peak.compare_exchange_weak(seen, now);) {}
            SpinFor(1ms);
            running.fetch_sub(1);
        }));
    scope->Wait();
    assert(offCaller.load() && onHost.load() && peak.load() <= 3 && threads.size() <= 3);
    assert(scheduler.GetStatistics().highWater[Scheduler::kHostJobRow] >= 1);
    assert(!Scheduler::OnHostThread());

    auto one = Workers(2);
    one.hostThreads = 1;
    Scheduler serial(one);
    const auto serialScope = serial.CreateScope("order");
    std::vector<int> order;
    for (int i = 0; i != 32; ++i)
        assert(serial.DispatchHostJob(serialScope, "order", [&order, i](const auto&) { order.push_back(i); }));
    serialScope->Wait();
    assert(order.size() == 32 && std::is_sorted(order.begin(), order.end()));

    // A job pushed first goes ahead of the queued ones: the one thread is held while the others queue.
    std::promise<void> release;
    auto released = release.get_future().share();
    std::vector<int> ahead;
    assert(serial.DispatchHostJob(serialScope, "hold", [released](const auto&) { released.wait(); }));
    for (int i = 0; i != 3; ++i)
        assert(serial.DispatchHostJob(serialScope, "last", [&ahead, i](const auto&) { ahead.push_back(i); }));
    assert(serial.DispatchHostJob(serialScope, "first", [&ahead](const auto&) { ahead.push_back(-1); }, Scheduler::HostOrder::First));
    release.set_value();
    serialScope->Wait();
    assert((ahead == std::vector<int>{ -1, 0, 1, 2 }));
}

// Wakes during a pass coalesce into one more pass; a drain that throws stops the lane and reports once; Stop does not report.
void TestLanes()
{
    Scheduler scheduler(Workers(2));
    std::promise<void> release, inPass;
    const auto gate = release.get_future().share();
    auto entered = inPass.get_future();
    std::atomic_uint passes{ 0 }, refusals{ 0 };
    {
        org::async::Lane lane(scheduler, { "coalescing", Scheduler::Preparation, org::async::TaskDispatch::Cpu, [&] { ++refusals; } }, [&] {
            if (passes.fetch_add(1) == 0) {
                inPass.set_value();
                gate.wait();
            }
        });
        assert(lane.Name() == "coalescing");
        assert(lane.Wake());
        Ready(entered);
        for (unsigned i = 0; i != 5; ++i)
            assert(lane.Wake());
        release.set_value();
        assert(Eventually([&] { return passes.load() == 2; }));
        std::this_thread::sleep_for(10ms);
        assert(passes.load() == 2);
        lane.Stop();
        assert(!lane.Wake() && refusals.load() == 0);
    }
    std::promise<void> reported;
    auto report = reported.get_future();
    org::async::Lane throwing(scheduler, { "throwing", Scheduler::Coordinator, org::async::TaskDispatch::Controlled, [&] { reported.set_value(); } },
        [] { throw std::runtime_error("drain"); });
    assert(throwing.Wake());
    Ready(report);
    assert(!throwing.Wake());
}

// Jobs run once each, in post order, one at a time; Stop drops the queued ones and waits for the running one.
void TestJobLane()
{
    Scheduler scheduler(Workers(3));
    {
        std::vector<unsigned> order;  // the lane writes alone
        std::atomic_uint running{ 0 };
        std::atomic_bool overlapped{ false };
        std::promise<void> last;
        auto finished = last.get_future();
        org::async::JobLane<unsigned> lane(scheduler, { "ordered" }, [&](unsigned& a_job) {
            if (running.fetch_add(1) != 0)
                overlapped = true;
            order.push_back(a_job);
            running.fetch_sub(1);
            if (a_job == 199)
                last.set_value();
        });
        for (unsigned i = 0; i != 200; ++i)
            assert(lane.Post(i));
        Ready(finished);
        assert(!overlapped.load() && order.size() == 200);
        for (unsigned i = 0; i != 200; ++i)
            assert(order[i] == i);
    }
    std::promise<void> release, started;
    const auto gate = release.get_future().share();
    auto running = started.get_future();
    std::atomic_uint ran{ 0 };
    org::async::JobLane<int> lane(scheduler, { "stopped" }, [&](int& a_job) {
        ++ran;
        if (a_job == 0) {
            started.set_value();
            gate.wait();
        }
    });
    assert(lane.Post(0));
    Ready(running);
    for (int i = 1; i != 10; ++i)
        assert(lane.Post(i));
    auto stopping = std::async(std::launch::async, [&] { lane.Stop(); });
    for (const auto deadline = std::chrono::steady_clock::now() + 5s; lane.Post(-1) && std::chrono::steady_clock::now() < deadline;)
        std::this_thread::yield();
    assert(stopping.wait_for(10ms) == std::future_status::timeout);  // waits for the running job
    release.set_value();
    Ready(stopping);
    assert(ran.load() == 1 && !lane.Post(11) && !lane.Underlying().Wake());
}

// A pool whose jobs wait for work in their own domain leaves that work a thread.
void TestWaitingPoolPlan()
{
    Scheduler eight(Workers(8));  // four preparation slots
    const auto halved = org::async::PlanWaitingPool(eight, Scheduler::Preparation, Scheduler::Preparation.domain, Scheduler::Streaming);
    assert(halved.lanes == 2 && halved.shared && halved.taskClass.domain == Scheduler::Preparation.domain);
    const auto alone = org::async::PlanWaitingPool(eight, Scheduler::Coordinator, Scheduler::Coordinator.domain, Scheduler::Streaming);
    assert(alone.lanes == 1 && !alone.shared && alone.taskClass.domain == Scheduler::Streaming.domain);
    const auto apart = org::async::PlanWaitingPool(eight, Scheduler::Streaming, Scheduler::Preparation.domain, Scheduler::Streaming);
    assert(apart.lanes == Scheduler::kDefaultStreamingWorkers && !apart.shared && apart.taskClass.domain == Scheduler::Streaming.domain);
}

// oneTBB enqueues from a thread outside every arena are counted by how long they took. A dispatch enqueues only when it
// starts a runner, so there are at most as many as dispatches.
void TestExternalEnqueues()
{
    Scheduler scheduler(Workers(2));
    const auto scope = scheduler.CreateScope("external");
    for (unsigned i = 0; i != 100; ++i)
        assert(scheduler.SubmitCpu(scope, 0, 1, "external", [](const auto&) {}));
    scope->Wait();
    const auto stats = scheduler.GetStatistics();
    std::uint64_t counted = 0;
    for (const auto bucket : stats.externalEnqueues)
        counted += bucket;
    assert(counted >= 1 && counted <= 100 && counted == stats.runnerStarts[Scheduler::Preparation.domain] && stats.maxExternalEnqueueNanoseconds > 0);
    assert(stats.runs[Scheduler::Preparation.domain] == 100);
}

// A class's jobs start in dispatch order, so a job that waits for the one dispatched before it never waits for one that has
// not started, even with one worker (oneTBB's own queue reorders).
void TestDispatchOrder()
{
    for (const unsigned workers : { 1u, 4u }) {
        Scheduler scheduler(Workers(workers));
        const auto scope = scheduler.CreateScope("order");
        std::atomic<unsigned> done{ 0 };
        std::atomic_bool inOrder{ true };
        constexpr unsigned kJobs = 400;
        for (unsigned i = 0; i != kJobs; ++i)
            assert(scheduler.DispatchFrameCritical(scope, "chained", [&, i](const auto&) {
                for (auto seen = done.load(); seen < i; seen = done.load())
                    done.wait(seen);
                if (done.load() != i)
                    inOrder = false;
                done.store(i + 1);
                done.notify_all();
            }));
        scope->Wait();
        assert(inOrder.load() && done.load() == kJobs);
        const auto stats = scheduler.GetStatistics();
        // Each runner a dispatch started took at least one job.
        assert(stats.runnerStarts[Scheduler::kFrameCriticalRow] >= 1 && stats.runnerStarts[Scheduler::kFrameCriticalRow] <= kJobs);
    }
}

// Host threads take Preparation jobs that no worker is free for, keeping one free for host jobs; a Background job that waits
// for a Preparation job does not starve it with every worker held.
void TestHostsTakePreparation()
{
    auto desc = Workers(2);
    desc.hostThreads = 2;
    Scheduler scheduler(desc);
    const auto scope = scheduler.CreateScope("shared");
    std::promise<void> release;
    const auto gate = release.get_future().share();
    std::atomic<unsigned> holding{ 0 };
    // Both workers held, by Background jobs: host threads never take those.
    scheduler.SetBackgroundWide(true);
    for (unsigned i = 0; i != 2; ++i)
        assert(scheduler.Dispatch(scope, Scheduler::Background, org::async::TaskDispatch::Cpu, "hold worker", [&](const auto&) {
            holding.fetch_add(1);
            gate.wait();
        }));
    assert(Eventually([&] { return holding.load() == 2; }));
    std::promise<bool> onHost;
    auto onHostResult = onHost.get_future();
    std::promise<void> releaseHost;
    const auto hostGate = releaseHost.get_future().share();
    assert(scheduler.SubmitCpu(scope, 0, 1, "on a host", [&](const auto&) {
        const auto cls = Scheduler::CurrentClass();
        onHost.set_value(Scheduler::OnHostThread() && cls && cls->domain == Scheduler::Preparation.domain && !Scheduler::CurrentArenaSlot());
        hostGate.wait();
    }));
    assert(Ready(onHostResult));
    // The other host thread stays free for host jobs: another Preparation job waits, a host job runs at once.
    std::atomic_bool waitedRan{ false };
    assert(scheduler.SubmitCpu(scope, 0, 1, "waits", [&](const auto&) { waitedRan = true; }));
    std::promise<void> hostJob;
    auto hostJobDone = hostJob.get_future();
    assert(scheduler.DispatchHostJob(scope, "host job", [&](const auto&) { hostJob.set_value(); }));
    Ready(hostJobDone);
    std::this_thread::sleep_for(20ms);
    assert(!waitedRan.load());
    releaseHost.set_value();
    release.set_value();
    scope->Wait();
    assert(waitedRan.load());
    const auto stats = scheduler.GetStatistics();
    assert(stats.hostPreparationJobs >= 1);

    // One worker, held by a Background job that waits for a Preparation job it dispatched: a host thread runs that one.
    auto one = Workers(1);
    one.hostThreads = 2;
    Scheduler starved(one);
    const auto starvedScope = starved.CreateScope("starved");
    std::promise<void> finished;
    auto finishedResult = finished.get_future();
    assert(starved.Dispatch(starvedScope, Scheduler::Background, org::async::TaskDispatch::Cpu, "compile", [&](const auto&) {
        std::promise<void> stage;
        auto staged = stage.get_future();
        assert(starved.SubmitCpu(starvedScope, 0, 1, "stage", [&](const auto&) { stage.set_value(); }));
        Ready(staged);
        finished.set_value();
    }));
    Ready(finishedResult);
    starvedScope->Wait();
}

// A lane for the process's life, on a scheduler that is never destroyed either. Last: it keeps its worker limit.
void TestProcessLane()
{
    auto* forever = new Scheduler(Workers(1));
    std::promise<void> drained;
    auto drainedOnce = drained.get_future();
    std::atomic_bool once{ false };
    auto& pump = org::async::MakeLane(*forever, { "forever" }, [&] {
        if (!once.exchange(true))
            drained.set_value();
    });
    assert(pump.Notify());
    Ready(drainedOnce);
}

int main()
{
    Run("TestClassesAndScopes", TestClassesAndScopes);
    Run("TestStrandsAndFailures", TestStrandsAndFailures);
    Run("TestShutdown", TestShutdown);
    Run("TestParallelFor", TestParallelFor);
    Run("TestParallelForLimits", TestParallelForLimits);
    Run("TestParallelForIsolation", TestParallelForIsolation);
    Run("TestFrameArenaFirst", TestFrameArenaFirst);
    Run("TestBackground", TestBackground);
    Run("TestCounts", TestCounts);
    Run("TestHostJobs", TestHostJobs);
    Run("TestLanes", TestLanes);
    Run("TestJobLane", TestJobLane);
    Run("TestWaitingPoolPlan", TestWaitingPoolPlan);
    Run("TestExternalEnqueues", TestExternalEnqueues);
    Run("TestDispatchOrder", TestDispatchOrder);
    Run("TestHostsTakePreparation", TestHostsTakePreparation);
    Run("TestProcessLane", TestProcessLane);
}
