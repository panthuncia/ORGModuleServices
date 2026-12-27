// BuildPump on a hand-run dispatcher: kind order, widths, background builds and their promotion, the foreground progress and the
// stats. Then a run on real threads. CPU only.

#include <ORGModuleServices/Async/BuildPump.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace org::async;

namespace {

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what);
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

// Dispatches into a list the test runs one at a time.
struct Manual {
    std::deque<std::pair<BuildPool, std::function<void()>>> runs;
    unsigned foregroundWidth = 1, backgroundWidth = 1;

    BuildPump::Host Host() {
        return { .dispatch = [this](BuildPool a_pool, std::function<void()> a_run) { runs.emplace_back(a_pool, std::move(a_run)); },
            .width = [this](BuildPool a_pool) { return a_pool == BuildPool::Foreground ? foregroundWidth : backgroundWidth; },
            .recordStats = [] { return true; } };
    }
    unsigned Waiting(BuildPool a_pool) const {
        unsigned count = 0;
        for (const auto& run : runs) {
            count += run.first == a_pool;
        }
        return count;
    }
    // Runs the oldest dispatch. False when none is left.
    bool Step() {
        if (runs.empty()) {
            return false;
        }
        auto run = std::move(runs.front().second);
        runs.pop_front();
        run();
        return true;
    }
    void Drain() {
        while (Step()) {
        }
    }
};

void KindOrder() {
    Manual manual;
    BuildPump pump(manual.Host());
    std::string order;
    // The first submit takes the only foreground runner, which waits in the dispatch list until the test steps it.
    pump.Submit(BuildKind::Pipeline, [&] { order += 'P'; });
    pump.Submit(BuildKind::Background, [&] { order += 'B'; });
    pump.Submit(BuildKind::Reload, [&] { order += 'R'; });
    pump.Submit(BuildKind::Stage, [&] { order += 'S'; });
    pump.Submit(BuildKind::Pipeline, [&] { order += 'p'; });
    // One foreground runner and one background runner: no more than the widths.
    CHECK(manual.Waiting(BuildPool::Foreground) == 1);
    CHECK(manual.Waiting(BuildPool::Background) == 1);
    manual.Drain();
    // Stages, pipelines, a reload's work, then background builds, whichever runner takes them.
    CHECK(order == "SPpRB");
    CHECK(manual.runs.empty());
    const auto stats = pump.TakeStats();
    CHECK(stats.kinds[0].tasks == 1 && stats.kinds[1].tasks == 2 && stats.kinds[2].tasks == 1 && stats.kinds[3].tasks == 1);
    CHECK(stats.deepest == 5);
    CHECK(stats.width == 1 && stats.backgroundWidth == 1);
    // Taken: the next take is empty.
    CHECK(pump.TakeStats().kinds[1].tasks == 0);
}

void ForegroundSkipsBackground() {
    Manual manual;
    manual.backgroundWidth = 0;  // no background runner may start
    BuildPump pump(manual.Host());
    int ran = 0;
    pump.Submit(BuildKind::Background, [&] { ++ran; });
    CHECK(manual.runs.empty());
    pump.Submit(BuildKind::Stage, [&] { ++ran; });
    manual.Drain();
    // The foreground runner never takes a background build, but it does take a reload's work.
    CHECK(ran == 1);
    pump.Submit(BuildKind::Reload, [&] { ++ran; });
    manual.Drain();
    CHECK(ran == 2);
    manual.backgroundWidth = 1;
    pump.Submit(BuildKind::Background, [&] { ++ran; });
    manual.Drain();
    CHECK(ran == 4);
}

void Widths() {
    Manual manual;
    manual.foregroundWidth = 3;
    manual.backgroundWidth = 2;
    BuildPump pump(manual.Host());
    for (int i = 0; i < 10; ++i) {
        pump.Submit(BuildKind::Pipeline, [] {});
    }
    CHECK(manual.Waiting(BuildPool::Foreground) == 3);
    CHECK(manual.Waiting(BuildPool::Background) == 2);
    // A narrowed pool sheds runners as their tasks end.
    manual.backgroundWidth = 1;
    manual.Drain();
    CHECK(pump.TakeStats().kinds[1].tasks == 10);
}

void Progress() {
    Manual manual;
    BuildPump pump(manual.Host());
    CHECK(!pump.Progress().active);
    pump.Submit(BuildKind::Stage, [] {});
    pump.Submit(BuildKind::Pipeline, [] {});
    pump.Submit(BuildKind::Background, [] {});
    auto progress = pump.Progress();
    CHECK(progress.active && progress.total == 2 && progress.finished == 0);
    manual.Step();
    progress = pump.Progress();
    CHECK(progress.active && progress.total == 2 && progress.finished == 1);
    manual.Drain();
    CHECK(!pump.Progress().active);
    // A new batch counts from its own first task.
    pump.Submit(BuildKind::Pipeline, [] {});
    progress = pump.Progress();
    CHECK(progress.active && progress.total == 1 && progress.finished == 0);
    manual.Drain();
}

void Background() {
    Manual manual;
    manual.backgroundWidth = 0;  // background builds wait
    BuildPump pump(manual.Host());
    int ran = 0;
    // Promoted after it was queued: it runs as a pipeline build, once.
    auto handle = std::make_shared<BackgroundBuild>();
    BackgroundSubmitter(pump, handle)([&] { ++ran; });
    manual.Drain();
    CHECK(ran == 0);
    handle->Promote();
    handle->Promote();
    manual.Drain();
    CHECK(ran == 1);
    manual.backgroundWidth = 1;
    pump.Submit(BuildKind::Background, [] {});  // a runner for the stale background entry
    manual.Drain();
    CHECK(ran == 1);
    // Promoted before it was queued: the submitter queues it as a pipeline build.
    manual.backgroundWidth = 0;
    auto early = std::make_shared<BackgroundBuild>();
    auto submit = BackgroundSubmitter(pump, early);
    early->Promote();
    submit([&] { ++ran; });
    manual.Drain();
    CHECK(ran == 2);
    // A promotion with no pump handle is ignored.
    BackgroundBuild none;
    none.Promote();
}

void Throws() {
    Manual manual;
    BuildPump pump(manual.Host());
    int ran = 0;
    pump.Submit(BuildKind::Pipeline, [] { throw 1; });
    pump.Submit(BuildKind::Pipeline, [&] { ++ran; });
    manual.Drain();
    CHECK(ran == 1);
}

void Threads() {
    std::mutex lock;
    std::vector<std::thread> threads;
    std::atomic<int> running{ 0 }, peak{ 0 }, done{ 0 };
    {
        BuildPump pump({ .dispatch =
                             [&](BuildPool, std::function<void()> a_run) {
                                 std::scoped_lock guard(lock);
                                 threads.emplace_back(std::move(a_run));
                             },
            .width = [](BuildPool a_pool) { return a_pool == BuildPool::Foreground ? 2u : 1u; },
            .recordStats = {} });
        constexpr int kTasks = 200;
        for (int i = 0; i < kTasks; ++i) {
            pump.Submit(static_cast<BuildKind>(i % kBuildKinds), [&] {
                const int now = ++running;
                for (int p = peak.load(); now > p && !peak.compare_exchange_weak(p, now);) {
                }
                std::this_thread::yield();
                --running;
                ++done;
            });
        }
        while (done.load() < kTasks) {
            std::this_thread::yield();
        }
        // Every runner hands its slot back; join them all before the pump goes.
        for (;;) {
            std::vector<std::thread> joining;
            {
                std::scoped_lock guard(lock);
                joining.swap(threads);
            }
            if (joining.empty()) {
                break;
            }
            for (auto& thread : joining) {
                thread.join();
            }
        }
        CHECK(pump.BusyNanoseconds() > 0);
        CHECK(!pump.Progress().active);
    }
    CHECK(done.load() == 200);
    CHECK(peak.load() <= 3);
}

}  // namespace

int main() {
    KindOrder();
    ForegroundSkipsBackground();
    Widths();
    Progress();
    Background();
    Throws();
    Threads();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("BuildPump tests passed\n");
    return 0;
}
