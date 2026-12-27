// Review round 6, area oms: what the async state graph owes the holder of a version. No device, one thread, deterministic
// (F7 alone uses the clock).
// Usage: oms6_state_graph <F2|F3|F4|F5|F6|F7>
// Exit: 0 pass, 1 bug, 2 the control or the setup is broken.
//
// Origin of the expected values: Async/StateGraph.h at AwaitExact ("Exactly one of the two runs, exactly once") and the
// documentation of ArtifactTermination ("it failed, was cancelled, was superseded, or the request was refused"), for F2, F5
// and F6; the statuses' names for F3 (a request answered as desired already is one whose version is on its way) and F4 (a
// cancelled version is not built again); ArtifactBuildResult::Retry(delay) for F7.
#include <ORGModuleServices/Async/StateGraph.h>

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Graph = org::async::AsyncStateGraph;
using Result = Graph::ArtifactBuildResult;
using Context = Graph::ArtifactBuildContext;
using org::async::ArtifactReadiness;
using Clock = std::chrono::steady_clock;

// Runs the graph's tasks in order on the thread that waits.
class QueueScheduler final : public org::async::GraphScheduler {
    struct Work { Clock::time_point due; Task task; };
    struct Tasks final : org::async::TaskScope, std::enable_shared_from_this<Tasks> {
        bool cancelled = false;
        std::deque<Work> queue;
        bool StopRequested() const noexcept override { return cancelled; }
        void Cancel() noexcept override { cancelled = true; }
        void Wait() const override {
            auto* self = const_cast<Tasks*>(this);
            while (!self->queue.empty()) {
                if (self->RunDue()) continue;
                auto first = self->queue.front().due;
                for (const auto& work : self->queue) if (work.due < first) first = work.due;
                std::this_thread::sleep_until(first);
            }
        }
        bool RunDue() {
            const auto now = Clock::now();
            for (std::size_t at = 0; at < queue.size(); ++at) {
                if (queue[at].due > now && !cancelled) continue;
                auto task = std::move(queue[at].task);
                queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(at));
                if (!cancelled) task({[self = shared_from_this()] { return self->cancelled; }});
                return true;
            }
            return false;
        }
    };
    std::vector<std::weak_ptr<Tasks>> scopes;

public:
    org::async::Scope CreateScope(std::string_view) override {
        auto scope = std::make_shared<Tasks>();
        scopes.push_back(scope);
        return scope;
    }
    bool Dispatch(const org::async::Scope& scope, org::async::TaskClass cls, org::async::TaskDispatch, std::string_view name, Task task,
        org::async::TaskTraceMetadata) override {
        return DispatchAfter(scope, {}, cls, name, std::move(task));
    }
    bool DispatchAfter(const org::async::Scope& scope, Clock::duration delay, org::async::TaskClass, std::string_view, Task task) override {
        const auto own = std::dynamic_pointer_cast<Tasks>(scope);
        if (!own || own->cancelled) return false;
        own->queue.push_back({delay.count() ? Clock::now() + delay : Clock::time_point{}, std::move(task)});
        return true;
    }
    // Runs what comes due within `time`, and leaves the rest queued.
    void RunFor(Clock::duration time) {
        const auto end = Clock::now() + time;
        while (Clock::now() < end) {
            bool ran = false;
            for (std::size_t i = 0; i < scopes.size(); ++i) if (const auto scope = scopes[i].lock()) ran |= scope->RunDue();
            if (!ran) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

// Work handed to a GPU: submitted, and complete once the test says so.
struct Gpu {
    bool complete = false;
    std::vector<std::function<void()>> subscribers;
    static std::shared_ptr<const org::async::GpuSubmissionSet> Submit(const std::shared_ptr<Gpu>& gpu) {
        auto set = std::make_shared<org::async::GpuSubmissionSet>();
        set->isSubmitted = [] { return true; };
        set->isComplete = [gpu] { return gpu->complete; };
        set->subscribe = [gpu](std::function<void()> notify) { gpu->subscribers.push_back(std::move(notify)); };
        set->completionNotificationsAreAuthoritative = true;
        return set;
    }
    void Finish() {
        complete = true;
        const auto notify = subscribers;
        for (const auto& call : notify) call();
    }
};

constexpr std::uint16_t kGpu = 0, kPlain = 1;

struct Outcome { int reached = 0, ended = 0; };

struct Bench {
    std::shared_ptr<QueueScheduler> scheduler = std::make_shared<QueueScheduler>();
    std::map<std::pair<std::uint64_t, std::uint64_t>, int> builds;           // of kPlain, by (id, revision)
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::shared_ptr<Gpu>> gpu;  // of kGpu, by (id, revision)
    std::function<void(const Context&)> during;                                // runs inside each kPlain build
    std::function<Result(const Context&, int)> result;                         // replaces the plain result
    Graph graph{scheduler, "oms"};
    std::vector<Graph::ArtifactAwaiter> awaiters;

    Bench() {
        Graph::ArtifactProducerRegistration onGpu, plain;
        onGpu.producer = [this](const Context& context) {
            auto& work = gpu[{context.key.primaryID, context.revision}];
            work = std::make_shared<Gpu>();
            return Result::Ready(Payload(context.revision), Gpu::Submit(work));
        };
        plain.producer = [this](const Context& context) {
            const int build = ++builds[{context.key.primaryID, context.revision}];
            if (during) during(context);
            return result ? result(context, build) : Result::Ready(Payload(context.revision));
        };
        graph.RegisterProducer(kGpu, onGpu);
        graph.RegisterProducer(kPlain, plain);
    }
    static org::async::ArtifactPayload Payload(std::uint64_t value) {
        return org::async::ArtifactPayload::Make(std::make_shared<const std::uint64_t>(value));
    }
    Graph::ArtifactRequestResult Post(Graph::ArtifactKey key, std::uint64_t revision,
        std::vector<Graph::ArtifactRequirement> requirements = {}, bool coalescible = false) {
        Graph::ArtifactIntent intent;
        intent.key = key;
        intent.desiredRevision = revision;
        intent.requirements = std::move(requirements);
        return graph.PostRequest(std::move(intent), coalescible);
    }
    void Await(const Graph::ArtifactRequestResult& version, Outcome& outcome) {
        awaiters.push_back(graph.AwaitExact(version.Handle(), ArtifactReadiness::GpuReady, 0, 0,
            [&outcome](const Graph::ArtifactSnapshot&) { ++outcome.reached; },
            [&outcome](const Graph::ArtifactTermination&) { ++outcome.ended; }));
    }
};

int Report(const char* id, bool pass, const char* expected, int reached, int ended) {
    if (pass) { std::printf("PASS %s\n", id); return 0; }
    std::printf("BUG %s: expected %s, got %d calls of onReached and %d of onTerminal\n", id, expected, reached, ended);
    return 1;
}

bool Control(bool holds, const char* what) {
    std::printf(holds ? "CONTROL ok: %s\n" : "CONTROL broken: %s\n", what);
    return holds;
}

// A version is awaited; its address is released, once while its GPU work runs and once while it waits for a dependency.
int F2() {
    Outcome done, running, blocked;  // before the bench: its awaiters refer to them
    Bench bench;
    const auto finished = bench.Post({kGpu, 1, 0}, 1);
    const auto active = bench.Post({kGpu, 2, 0}, 1);
    const auto waiting = bench.Post({kPlain, 3, 0}, 1, {org::async::Exact(active.Handle(), ArtifactReadiness::GpuReady)});
    bench.graph.WaitIdle();
    bench.Await(finished, done);
    bench.Await(active, running);
    bench.Await(waiting, blocked);
    bench.graph.WaitIdle();
    if (done.reached + done.ended + running.reached + running.ended + blocked.reached + blocked.ended != 0) return Control(false, "nothing ends before its GPU work"), 2;
    bench.gpu[{1, 1}]->Finish();
    bench.graph.WaitIdle();
    if (!Control(done.reached == 1 && done.ended == 0, "a version left alone reaches GpuReady and tells its awaiter")) return 2;
    bench.graph.Release({kPlain, 3, 0});
    bench.graph.WaitIdle();
    bench.graph.Release({kGpu, 2, 0});
    bench.graph.WaitIdle();
    bench.gpu[{2, 1}]->Finish();
    bench.graph.WaitIdle();
    const int first = Report("oms-F2", blocked.reached + blocked.ended == 1, "one call for a blocked version whose address was released", blocked.reached, blocked.ended);
    const int second = Report("oms-F2", running.reached + running.ended == 1, "one call for a version released while its GPU work ran", running.reached, running.ended);
    return first | second;
}

// A request, a Cancel before it was built, and the same request again.
int F3() {
    const auto run = [](bool release) {
        Bench bench;
        const auto input = bench.Post({kGpu, 1, 0}, 1);
        const std::vector<Graph::ArtifactRequirement> needs{org::async::Exact(input.Handle(), ArtifactReadiness::GpuReady)};
        const auto first = bench.Post({kPlain, 2, 0}, 1, needs);
        bench.graph.WaitIdle();
        if (release) bench.graph.Release({kPlain, 2, 0}); else bench.graph.Cancel({kPlain, 2, 0});
        bench.graph.WaitIdle();
        bench.gpu[{1, 1}]->Finish();
        bench.graph.WaitIdle();
        if (bench.builds[{2, 1}] != 0) return -1;
        const auto again = bench.Post({kPlain, 2, 0}, 1, needs);
        bench.graph.WaitIdle();
        return bench.graph.Snapshot(again.version).readiness == ArtifactReadiness::GpuReady ? 1 : 0;
    };
    if (!Control(run(true) == 1, "after Release the same request is built")) return 2;
    const int cancelled = run(false);
    if (cancelled < 0) return Control(false, "the version is not built before the second request"), 2;
    if (cancelled == 1) { std::puts("PASS oms-F3"); return 0; }
    std::puts("BUG oms-F3: expected the request made again after Cancel to be built, got no build and no ready version");
    return 1;
}

// The address is cancelled and asked for a newer revision while revision 1 is being built.
int F4() {
    const auto run = [](bool cancel, int& first, bool& ready) {
        Bench bench;
        bool posted = false;
        Graph::ArtifactRequestResult next;
        bench.during = [&](const Context& context) {
            if (std::exchange(posted, true)) return;
            if (cancel) bench.graph.Cancel(context.key);
            next = bench.Post({kPlain, 1, 0}, 2);
        };
        const auto start = bench.Post({kPlain, 1, 0}, 1);
        bench.graph.WaitIdle();
        first = bench.builds[{1, 1}];
        ready = posted && bench.graph.Snapshot(next.version).readiness == ArtifactReadiness::GpuReady && bench.builds[{1, 2}] == 1;
    };
    int builds = 0;
    bool ready = false;
    run(false, builds, ready);
    if (!Control(builds == 1 && ready, "without Cancel each revision is built once")) return 2;
    run(true, builds, ready);
    if (builds == 1 && ready) { std::puts("PASS oms-F4"); return 0; }
    std::printf("BUG oms-F4: expected 1 build of the cancelled revision and a ready successor, got %d builds, successor %s\n", builds, ready ? "ready" : "not ready");
    return 1;
}

// A latest-wins version that waits is replaced by the next one: its awaiter is told that it was superseded.
int F5() {
    const auto run = [](bool replace, Outcome& outcome) {
        Bench bench;
        const auto input = bench.Post({kGpu, 1, 0}, 1);
        const std::vector<Graph::ArtifactRequirement> needs{org::async::Exact(input.Handle(), ArtifactReadiness::GpuReady)};
        const auto first = bench.Post({kPlain, 2, 0}, 1, needs, true);
        bench.graph.WaitIdle();
        bench.Await(first, outcome);
        bench.graph.WaitIdle();
        Graph::ArtifactRequestResult second;
        if (replace) second = bench.Post({kPlain, 2, 0}, 2, needs, true);
        bench.graph.WaitIdle();
        bench.gpu[{1, 1}]->Finish();
        bench.graph.WaitIdle();
        return !replace || bench.graph.Snapshot(second.version).readiness == ArtifactReadiness::GpuReady;
    };
    Outcome kept, replaced;
    if (!Control(run(false, kept) && kept.reached == 1 && kept.ended == 0, "a version that is not replaced tells its awaiter")) return 2;
    if (!Control(run(true, replaced), "the version that replaces it is built")) return 2;
    return Report("oms-F5", replaced.reached + replaced.ended == 1, "one call for a latest-wins version replaced before its build", replaced.reached, replaced.ended);
}

// A newer revision is asked for while the GPU work of the first runs. Both complete.
int F6() {
    const auto run = [](bool next, Outcome& outcome, bool& dependent) {
        Bench bench;
        const auto first = bench.Post({kGpu, 1, 0}, 1);
        const auto user = bench.Post({kPlain, 2, 0}, 1, {org::async::Exact(first.Handle(), ArtifactReadiness::GpuReady)});
        bench.graph.WaitIdle();
        bench.Await(first, outcome);
        bench.graph.WaitIdle();
        Graph::ArtifactRequestResult second;
        if (next) second = bench.Post({kGpu, 1, 0}, 2);
        bench.graph.WaitIdle();
        for (auto& [_, work] : bench.gpu) work->Finish();
        bench.graph.WaitIdle();
        dependent = bench.graph.Snapshot(user.version).readiness == ArtifactReadiness::GpuReady;
        return !next || bench.graph.Snapshot(second.version).readiness == ArtifactReadiness::GpuReady;
    };
    Outcome alone, followed;
    bool dependent = false;
    if (!Control(run(false, alone, dependent) && alone.reached == 1 && dependent, "a version that nothing follows becomes GpuReady")) return 2;
    if (!Control(run(true, followed, dependent), "the version that follows becomes GpuReady")) return 2;
    if (!dependent) std::puts("BUG oms-F6: expected the version's exact dependent to be built once its GPU work was done, got one that waits for ever");
    const int told = Report("oms-F6", followed.reached + followed.ended == 1, "one call for a version whose GPU work completed after its successor began", followed.reached, followed.ended);
    return dependent ? told : 1;
}

// A producer asks to be retried after 20 ms while another waits for its retry in 20 s.
int F7() {
    const auto run = [](bool other) {
        Bench bench;
        bench.result = [](const Context& context, int build) {
            if (context.key.primaryID == 1) return Result::Retry(std::chrono::seconds(20));
            return build == 1 ? Result::Retry(std::chrono::milliseconds(20)) : Result::Ready(Bench::Payload(1));
        };
        Graph::ArtifactRequestResult slow;
        if (other) slow = bench.Post({kPlain, 1, 0}, 1);
        bench.scheduler->RunFor(std::chrono::milliseconds(200));
        const auto quick = bench.Post({kPlain, 2, 0}, 1);
        bench.scheduler->RunFor(std::chrono::seconds(2));
        return bench.builds[{2, 1}];
    };
    if (!Control(run(false) == 2, "alone it is built again within 2 s")) return 2;
    const int builds = run(true);
    if (builds == 2) { std::puts("PASS oms-F7"); return 0; }
    std::printf("BUG oms-F7: expected 2 builds within 2 s of a retry after 20 ms, got %d\n", builds);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    spdlog::set_level(spdlog::level::off);
    const std::pair<const char*, int (*)()> cases[] = {{"F2", F2}, {"F3", F3}, {"F4", F4}, {"F5", F5}, {"F6", F6}, {"F7", F7}};
    try {
        for (const auto& [name, run] : cases) if (argc > 1 && std::strcmp(argv[1], name) == 0) return run();
    } catch (const std::exception& error) {
        std::printf("CONTROL broken: %s\n", error.what());
        return 2;
    }
    std::puts("usage: oms6_state_graph <F2|F3|F4|F5|F6|F7>");
    return 2;
}
