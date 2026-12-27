// Review round 7, area oms: the async state graph. No device, one thread, deterministic.
// Usage: Regression_oms7_state_graph <F1|F1b|F2>
// Exit: 0 pass, 1 bug, 2 the control or the setup is broken.
//
// Origin of the expected values:
// F1: a Latest edge "describes a derived address" (StateGraphImplementation.h, QueueLatestSuccessor): when the dependency
//     advances, the consumer is built again from the new version. The control does the same steps with one more WaitIdle.
// F1b: the same rule, for a consumer whose own GPU work is submitted and complete in one pass. The control sees them in two.
// F2: Async/StateGraph.h at AwaitExact: "Exactly one of the two runs, exactly once".
#include <ORGModuleServices/Async/StateGraph.h>

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Graph = org::async::AsyncStateGraph;
using Result = Graph::ArtifactBuildResult;
using Context = Graph::ArtifactBuildContext;
using org::async::ArtifactReadiness;

// Runs the graph's tasks in order on the thread that waits. Nothing here is ever delayed.
class QueueScheduler final : public org::async::GraphScheduler {
    struct Tasks final : org::async::TaskScope, std::enable_shared_from_this<Tasks> {
        bool cancelled = false;
        std::deque<Task> queue;
        bool StopRequested() const noexcept override { return cancelled; }
        void Cancel() noexcept override { cancelled = true; }
        void Wait() const override {
            auto* self = const_cast<Tasks*>(this);
            while (!self->queue.empty()) {
                auto task = std::move(self->queue.front());
                self->queue.pop_front();
                if (!cancelled) task({[own = self->shared_from_this()] { return own->cancelled; }});
            }
        }
    };

public:
    org::async::Scope CreateScope(std::string_view) override { return std::make_shared<Tasks>(); }
    bool Dispatch(const org::async::Scope& scope, org::async::TaskClass, org::async::TaskDispatch, std::string_view, Task task,
        org::async::TaskTraceMetadata) override {
        const auto own = std::dynamic_pointer_cast<Tasks>(scope);
        if (!own || own->cancelled) return false;
        own->queue.push_back(std::move(task));
        return true;
    }
    bool DispatchAfter(const org::async::Scope& scope, std::chrono::steady_clock::duration, org::async::TaskClass cls, std::string_view name,
        Task task) override {
        return Dispatch(scope, cls, {}, name, std::move(task), {});
    }
};

// Work handed to a GPU: submitted, and complete once the test says so.
struct Gpu {
    bool submitted = true;
    bool complete = false;
    std::vector<std::function<void()>> subscribers;
    static std::shared_ptr<const org::async::GpuSubmissionSet> Submit(const std::shared_ptr<Gpu>& gpu) {
        auto set = std::make_shared<org::async::GpuSubmissionSet>();
        set->isSubmitted = [gpu] { return gpu->submitted; };
        set->isComplete = [gpu] { return gpu->complete; };
        set->subscribe = [gpu](std::function<void()> notify) { gpu->subscribers.push_back(std::move(notify)); };
        set->completionNotificationsAreAuthoritative = true;
        return set;
    }
    void Notify() const {
        const auto notify = subscribers;
        for (const auto& call : notify) call();
    }
    void Finish() {
        submitted = complete = true;
        Notify();
    }
};

constexpr std::uint16_t kGpu = 0, kPlain = 1;
const Graph::ArtifactKey kA{kGpu, 1, 0}, kB{kPlain, 2, 0}, kC{kPlain, 3, 0}, kD{kGpu, 4, 0};

struct Outcome { int reached = 0, ended = 0; };

struct Bench {
    std::vector<std::shared_ptr<Gpu>> gpu;       // of each kGpu build, in order
    std::function<void(const Context&)> during;  // runs inside each kPlain build
    std::vector<std::uint64_t> seenByGpuBuilds;  // the revision of the first dependency of each kGpu build, in order
    bool submitAtOnce = true;                    // whether the GPU work of a kGpu build counts as submitted from the start
    Graph graph{std::make_shared<QueueScheduler>(), "oms7"};
    std::vector<Graph::ArtifactAwaiter> awaiters;

    Bench() {
        Graph::ArtifactProducerRegistration onGpu, plain;
        onGpu.producer = [this](const Context& context) {
            gpu.push_back(std::make_shared<Gpu>());
            gpu.back()->submitted = submitAtOnce;
            seenByGpuBuilds.push_back(context.dependencies.empty() ? 0 : context.dependencies.front().revision);
            return Result::Ready(Payload(context.revision), Gpu::Submit(gpu.back()));
        };
        plain.producer = [this](const Context& context) {
            if (during) during(context);
            return Result::Ready(Payload(context.revision));
        };
        graph.RegisterProducer(kGpu, onGpu);
        graph.RegisterProducer(kPlain, plain);
    }
    static org::async::ArtifactPayload Payload(std::uint64_t value) {
        return org::async::ArtifactPayload::Make(std::make_shared<const std::uint64_t>(value));
    }
    Graph::ArtifactRequestResult Post(Graph::ArtifactKey key, std::uint64_t revision, std::vector<Graph::ArtifactRequirement> requirements = {}) {
        Graph::ArtifactIntent intent;
        intent.key = key;
        intent.desiredRevision = revision;
        intent.requirements = std::move(requirements);
        return graph.PostRequest(std::move(intent), false);
    }
};

// C is built from the latest A and B. A1's GPU work ends, and B2 is built. Returns the revision of B in C's last build, and 0
// when the setup went wrong.
std::uint64_t LastBSeenByC(bool together) {
    std::uint64_t seen = 0;
    Bench bench;
    bench.during = [&](const Context& context) {
        if (context.key == kC)
            for (const auto& dependency : context.dependencies)
                if (dependency.key == kB) seen = dependency.revision;
        // The end of the GPU work reaches the graph in the same pass as B2.
        if (together && context.key == kB && context.revision == 2) bench.gpu.at(0)->Finish();
    };
    bench.Post(kA, 1);
    bench.Post(kB, 1);
    bench.Post(kC, 1, {org::async::Latest(kA, ArtifactReadiness::UploadSubmitted), org::async::Latest(kB, ArtifactReadiness::GpuReady)});
    bench.graph.WaitIdle();
    if (seen != 1 || bench.gpu.size() != 1) return 0;
    if (!together) {
        bench.gpu[0]->Finish();
        bench.graph.WaitIdle();
    }
    bench.Post(kB, 2);
    bench.graph.WaitIdle();
    if (bench.graph.Snapshot(kA).readiness != ArtifactReadiness::GpuReady || bench.graph.Snapshot(kB).revision != 2) return 0;
    return seen;
}

int F1() {
    if (LastBSeenByC(false) != 2) { std::puts("CONTROL broken: C is not built again from B2"); return 2; }
    std::puts("CONTROL ok: one pass each, C is built again from B2");
    const auto seen = LastBSeenByC(true);
    if (seen == 0) { std::puts("SETUP broken: A1 or B2 did not finish"); return 2; }
    if (seen == 2) { std::puts("PASS oms-F1"); return 0; }
    std::printf("BUG oms-F1: expected C built from B revision 2, got %llu\n", static_cast<unsigned long long>(seen));
    return 1;
}

// D is built from the latest B, and its GPU work is not submitted yet when B2 is built. Returns the revision of B in D's last build.
std::uint64_t LastBSeenByD(bool together) {
    Bench bench;
    bench.submitAtOnce = false;
    bench.Post(kB, 1);
    bench.Post(kD, 1, {org::async::Latest(kB, ArtifactReadiness::GpuReady)});
    bench.graph.WaitIdle();
    if (bench.seenByGpuBuilds != std::vector<std::uint64_t>{1}) return 0;
    bench.Post(kB, 2);
    bench.graph.WaitIdle();
    if (bench.seenByGpuBuilds.size() != 1 || bench.graph.Snapshot(kB).revision != 2) return 0;
    const auto first = bench.gpu[0];
    if (!together) {
        first->submitted = true;
        first->Notify();
        bench.graph.WaitIdle();
    }
    first->Finish();
    bench.graph.WaitIdle();
    return bench.seenByGpuBuilds.back();
}

int F1b() {
    if (LastBSeenByD(false) != 2) { std::puts("CONTROL broken: D is not built again from B2 once its work is submitted"); return 2; }
    std::puts("CONTROL ok: D is built again from B2 once its work is submitted");
    const auto seen = LastBSeenByD(true);
    if (seen == 0) { std::puts("SETUP broken: D1 or B2 did not build"); return 2; }
    if (seen == 2) { std::puts("PASS oms-F1b"); return 0; }
    std::printf("BUG oms-F1b: expected D built from B revision 2, got %llu\n", static_cast<unsigned long long>(seen));
    return 1;
}

// A1 was built from B1 and its GPU work runs. B2 is requested, in one run with an edge back to A, which closes a cycle.
Outcome EndOfA1(bool closeCycle, bool& broken) {
    Outcome outcome;
    Bench bench;
    bench.Post(kB, 1);
    const auto a1 = bench.Post(kA, 1, {org::async::Latest(kB, ArtifactReadiness::GpuReady)});
    bench.graph.WaitIdle();
    broken = bench.gpu.size() != 1;
    if (broken) return outcome;
    bench.awaiters.push_back(bench.graph.AwaitExact(a1.Handle(), ArtifactReadiness::GpuReady, 0, 0,
        [&outcome](const Graph::ArtifactSnapshot&) { ++outcome.reached; },
        [&outcome](const Graph::ArtifactTermination&) { ++outcome.ended; }));
    std::vector<Graph::ArtifactRequirement> requirements;
    if (closeCycle) requirements.push_back(org::async::Latest(kA, ArtifactReadiness::UploadSubmitted));
    bench.Post(kB, 2, std::move(requirements));
    bench.graph.WaitIdle();
    const auto first = bench.gpu[0];
    first->Finish();
    bench.graph.WaitIdle();
    bench.awaiters.clear();
    return outcome;
}

int F2() {
    bool broken = false;
    const auto open = EndOfA1(false, broken);
    if (broken || open.reached != 1 || open.ended != 0) { std::puts("CONTROL broken: without a cycle, A1 does not reach GpuReady"); return 2; }
    std::puts("CONTROL ok: without a cycle, A1 reaches GpuReady and tells its awaiter");
    const auto closed = EndOfA1(true, broken);
    if (broken) { std::puts("SETUP broken: A1 was not built"); return 2; }
    if (closed.reached + closed.ended == 1) { std::puts("PASS oms-F2"); return 0; }
    std::printf("BUG oms-F2: expected one call for A1, got %d of onReached and %d of onTerminal\n", closed.reached, closed.ended);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    spdlog::set_level(spdlog::level::off);
    const std::string_view which = argc > 1 ? argv[1] : "";
    try {
        if (which == "F1") return F1();
        if (which == "F1b") return F1b();
        if (which == "F2") return F2();
    } catch (const std::exception& error) {
        std::printf("SETUP broken: %s\n", error.what());
        return 2;
    }
    std::puts("usage: Regression_oms7_state_graph <F1|F1b|F2>");
    return 2;
}
