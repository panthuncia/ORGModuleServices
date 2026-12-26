// Review 2026-12-26, area oms: the oneTBB scheduler, OpenRenderGraph's task service over it, and SlotTable. CPU only.
// Usage: oms_async F2 | F3 | F7 | F8. Returns 0 pass, 1 the bug is present, 2 a broken control or setup, 77 skipped.

#include <ORGModuleServices/Async/SchedulerTaskService.h>
#include <ORGModuleServices/Async/SlotTable.h>
#include <ORGModuleServices/Async/TbbScheduler.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <thread>

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <Windows.h>
#endif

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Scheduler = org::async::TbbScheduler;

namespace {

Scheduler::Desc Workers(unsigned workers) {
    Scheduler::Desc desc;
    desc.workers = workers;
    return desc;
}

template <class Predicate>
bool Within(Clock::duration limit, Predicate done) {
    for (const auto deadline = Clock::now() + limit; Clock::now() < deadline;) {
        if (done()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return done();
}

// Ends the process without joining threads that will never finish.
[[noreturn]] void End(int code) {
    std::fflush(stdout);
    std::_Exit(code);
}

// F2: a delayed dispatch that passed the stop check, and reaches the timer's list after the timer thread left.
// Expected value: State::Accept's own comment ("Shutdown's wait for zero also covers a dispatch that races it") and Shutdown's
// contract ("Later dispatches are refused, queued and delayed jobs run as cancelled").
// The dispatching thread is suspended at a random instruction while Shutdown runs, then resumed, which stands for an ordinary
// preemption there. The scheduler's code is not changed.
int DelayedDispatchDuringShutdown() {
#ifdef _WIN32
    {
        auto scheduler = std::make_shared<Scheduler>(Workers(1));
        const auto scope = scheduler->CreateScope("control");
        const bool accepted = scheduler->DispatchAfter(scope, 1h, Scheduler::Preparation, "control", [](const org::async::TaskContext&) {});
        auto done = std::make_shared<std::atomic_bool>(false);
        std::thread stop([scheduler, done] { scheduler->Shutdown(); done->store(true); });
        if (!accepted || !Within(3s, [&] { return done->load(); })) {
            std::printf("CONTROL broken: a quiet shutdown did not drop its delayed job\n");
            End(2);
        }
        stop.join();
        std::printf("CONTROL ok\n");
    }
    std::uint32_t random = 12345;
    const auto end = Clock::now() + 8s;
    int rounds = 0;
    for (; Clock::now() < end; ++rounds) {
        auto scheduler = std::make_shared<Scheduler>(Workers(1));
        const auto scope = scheduler->CreateScope("race");
        std::atomic_bool started{ false }, go{ false };
        auto done = std::make_shared<std::atomic_bool>(false);
        std::thread stop([&go, scheduler, done] {
            while (!go.load()) std::this_thread::yield();
            scheduler->Shutdown();
            done->store(true);
        });
        std::thread dispatcher([&] {
            started = true;
            while (scheduler->DispatchAfter(scope, 1h, Scheduler::Preparation, "race", [](const org::async::TaskContext&) {})) {}
        });
        while (!started.load()) std::this_thread::yield();
        random = random * 1664525u + 1013904223u;
        for (const auto until = Clock::now() + std::chrono::microseconds(20 + (random >> 16) % 150); Clock::now() < until;) {}
        const auto handle = static_cast<HANDLE>(dispatcher.native_handle());
        // While it is suspended the thread may hold the heap's lock, so nothing here allocates or prints.
        if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
            go = true;
            End(2);
        }
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        (void)GetThreadContext(handle, &context); // Returns once the thread is really suspended.
        go = true;
        Sleep(5);
        ResumeThread(handle);
        if (!Within(2s, [&] { return done->load(); })) {
            std::printf("BUG oms-F2: expected Shutdown to return, got a wait of over 2 s in round %d (delayed jobs left: %zu)\n", rounds,
                scheduler->GetStatistics().queued[Scheduler::Preparation.domain]);
            End(1);
        }
        dispatcher.join();
        stop.join();
    }
    std::printf("PASS oms-F2 (%d rounds)\n", rounds);
    return 0;
#else
    std::printf("SKIPPED: the interleaving is made with SuspendThread\n");
    return 77;
#endif
}

// F3. Expected value: the service's scopes "Cancel drops those not yet started", and the scheduler's own scope, the control,
// drops a delayed job at once.
int CancelDelayedTask() {
    constexpr auto kDelay = 3s;
    Scheduler scheduler(Workers(2));
    {
        const auto scope = scheduler.CreateScope("control");
        const bool accepted = scheduler.DispatchAfter(scope, kDelay, Scheduler::Preparation, "control", [](const org::async::TaskContext&) {});
        const auto start = Clock::now();
        scope->CancelAndWait();
        if (!accepted || Clock::now() - start > 1s) {
            std::printf("CONTROL broken: the scheduler's own scope did not drop its delayed job\n");
            return 2;
        }
        std::printf("CONTROL ok\n");
    }
    const auto service = org::async::CreateSchedulerTaskService(scheduler);
    const auto scope = service->CreateScope("delayed");
    std::atomic_bool ran{ false };
    if (!service->ScheduleAfter(scope, kDelay, org::runtime::TaskPriority::Background, "delayed", [&] { ran = true; })) {
        std::printf("SETUP broken: the delayed task was refused\n");
        return 2;
    }
    const auto start = Clock::now();
    scope->CancelAndWait();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (waited > 1000) {
        std::printf("BUG oms-F3: expected CancelAndWait to drop the delayed task at once, got a wait of %lld ms (ran: %d)\n",
            static_cast<long long>(waited), ran.load());
        return 1;
    }
    std::printf("PASS oms-F3\n");
    return 0;
}

// F7. Expected value: SetBackgroundWide's comment, "Background jobs may use every worker while a_wide". Four workers: one
// Background job at once when narrow, four when wide.
int WidenedBackground() {
    auto scheduler = std::make_unique<Scheduler>(Workers(4));
    const auto scope = scheduler->CreateScope("background");
    std::atomic_uint running{ 0 };
    std::atomic_bool release{ false };
    const auto job = [&](const org::async::TaskContext&) {
        ++running;
        while (!release.load()) std::this_thread::sleep_for(1ms);
        --running;
    };
    const auto dispatch = [&] { return scheduler->Dispatch(scope, Scheduler::Background, org::async::TaskDispatch::Cpu, "long", job); };
    // Control: widened first, the four jobs run together.
    scheduler->SetBackgroundWide(true);
    for (int i = 0; i != 4; ++i) (void)dispatch();
    const bool wide = Within(3s, [&] { return running.load() == 4; });
    release = true;
    scope->Wait();
    if (!wide) {
        std::printf("CONTROL broken: four Background jobs did not run at once on a wide scheduler\n");
        return 2;
    }
    std::printf("CONTROL ok\n");
    // The jobs queued before the widening.
    release = false;
    scheduler->SetBackgroundWide(false);
    for (int i = 0; i != 4; ++i) (void)dispatch();
    if (!Within(3s, [&] { return running.load() == 1; })) {
        std::printf("SETUP broken: no Background job started\n");
        End(2);
    }
    scheduler->SetBackgroundWide(true);
    const bool widened = Within(1s, [&] { return running.load() == 4; });
    const unsigned got = running.load();
    release = true;
    scope->Wait();
    if (!widened) {
        std::printf("BUG oms-F7: expected the 4 queued jobs to run at once after SetBackgroundWide(true), got %u with 3 workers idle\n", got);
        return 1;
    }
    std::printf("PASS oms-F7\n");
    return 0;
}

// F8. Expected value: Recycle's comment, it puts a retired slot back "unless it was reused or cleared since".
int RecycleAfterClear() {
    std::uint32_t slot = 0, generation = 0;
    const auto take = [&](std::uint32_t a_slot, std::uint32_t a_generation) { slot = a_slot; generation = a_generation; };
    {
        // Control: without Clear, a recycle for an older use of the slot is ignored.
        org::async::SlotTable table;
        const auto first = table.Allocate().slot;
        table.Free(first);
        table.TakeRetiring(take);
        const auto oldGeneration = generation;
        table.Recycle(slot, generation);
        table.Free(table.Allocate().slot);
        table.TakeRetiring(take);
        table.Recycle(first, oldGeneration);
        if (!table.Allocate().grown) {
            std::printf("CONTROL broken: a stale recycle freed a retiring slot without Clear\n");
            return 2;
        }
        std::printf("CONTROL ok\n");
    }
    org::async::SlotTable table;
    const auto first = table.Allocate().slot;
    table.Free(first);
    table.TakeRetiring(take); // A publication names this use of the slot. Its recycle comes late.
    const auto lateSlot = slot, lateGeneration = generation;
    table.Clear();
    table.Free(table.Allocate().slot);
    table.TakeRetiring(take); // The new use is retiring too: a publication may still name it.
    table.Recycle(lateSlot, lateGeneration);
    const auto next = table.Allocate();
    if (!next.grown) {
        std::printf("BUG oms-F8: expected the recycle from before Clear to be ignored, got retiring slot %u handed out again\n", next.slot);
        return 1;
    }
    std::printf("PASS oms-F8\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view id = argc > 1 ? argv[1] : "";
    if (id == "F2") return DelayedDispatchDuringShutdown();
    if (id == "F3") return CancelDelayedTask();
    if (id == "F7") return WidenedBackground();
    if (id == "F8") return RecycleAfterClear();
    std::printf("usage: oms_async F2|F3|F7|F8\n");
    return 2;
}
