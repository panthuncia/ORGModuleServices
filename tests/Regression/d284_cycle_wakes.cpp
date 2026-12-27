// What the async state graph owes the versions around a dependency cycle. No device, one thread, deterministic.
// A1 waits for any version of B, C waits for A1, and A2 is queued behind A1. B1 then asks for A1, which closes a cycle.
// Expected: Async/StateGraph.h at AwaitExact ("Exactly one of the two runs, exactly once"), for the cycle's versions and for the
// one that waits for them; and a version queued behind a failed one is built, as behind any other failure.
// Returns 0: passed, 1: the bug, 2: the control failed.
#include <ORGModuleServices/Async/StateGraph.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Graph = org::async::AsyncStateGraph;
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

public:
    org::async::Scope CreateScope(std::string_view) override { return std::make_shared<Tasks>(); }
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
};

constexpr std::uint16_t kKind = 0;
constexpr std::uint64_t kA = 1, kB = 2, kC = 3;

struct Outcome { int reached = 0, ended = 0; };

struct Ends {
    Outcome a1, a2, b1, c;
    int buildsOfA2 = 0;
};

Ends Run(bool closeCycle) {
    Ends ends;  // before the graph: its awaiters refer to them
    std::map<std::pair<std::uint64_t, std::uint64_t>, int> builds;  // by (id, revision)
    std::vector<Graph::ArtifactAwaiter> awaiters;
    Graph graph{std::make_shared<QueueScheduler>(), "d284"};
    Graph::ArtifactProducerRegistration producer;
    producer.producer = [&builds](const Graph::ArtifactBuildContext& context) {
        ++builds[{context.key.primaryID, context.revision}];
        return Graph::ArtifactBuildResult::Ready(org::async::ArtifactPayload::Make(std::make_shared<const std::uint64_t>(context.revision)));
    };
    graph.RegisterProducer(kKind, producer);

    const auto post = [&](std::uint64_t id, std::uint64_t revision, std::vector<Graph::ArtifactRequirement> requirements) {
        Graph::ArtifactIntent intent;
        intent.key = {kKind, id, 0};
        intent.desiredRevision = revision;
        intent.requirements = std::move(requirements);
        return graph.PostRequest(std::move(intent), false);
    };
    const auto await = [&](const Graph::ArtifactRequestResult& version, Outcome& outcome) {
        awaiters.push_back(graph.AwaitExact(version.Handle(), ArtifactReadiness::GpuReady, 0, 0,
            [&outcome](const Graph::ArtifactSnapshot&) { ++outcome.reached; },
            [&outcome](const Graph::ArtifactTermination&) { ++outcome.ended; }));
    };

    const auto a1 = post(kA, 1, {org::async::LatestAtLeast(Graph::ArtifactKey{kKind, kB, 0}, 1)});
    const auto c = post(kC, 1, {org::async::Exact(a1.Handle())});
    const auto a2 = post(kA, 2, {});
    await(a1, ends.a1);
    await(a2, ends.a2);
    await(c, ends.c);
    graph.WaitIdle();
    std::vector<Graph::ArtifactRequirement> ofB1;
    if (closeCycle) ofB1.push_back(org::async::Exact(a1.Handle()));
    const auto b1 = post(kB, 1, std::move(ofB1));
    await(b1, ends.b1);
    graph.WaitIdle();
    ends.buildsOfA2 = builds[{kA, 2}];
    awaiters.clear();
    return ends;
}

int g_bugs = 0;
void Expect(const char* what, const Outcome& got, int reached, int ended) {
    if (got.reached == reached && got.ended == ended) return;
    std::printf("BUG %s: expected %d calls of onReached and %d of onTerminal, got %d and %d\n", what, reached, ended, got.reached, got.ended);
    ++g_bugs;
}

} // namespace

int main() {
    const auto open = Run(false);
    for (const auto* outcome : {&open.a1, &open.a2, &open.b1, &open.c})
        if (outcome->reached != 1 || outcome->ended != 0 || open.buildsOfA2 != 1) {
            std::puts("CONTROL FAILED: without the edge that closes the cycle, not every version was built");
            return 2;
        }
    const auto closed = Run(true);
    Expect("A1 (in the cycle)", closed.a1, 0, 1);
    Expect("B1 (in the cycle)", closed.b1, 0, 1);
    Expect("C (waits for A1)", closed.c, 0, 1);
    Expect("A2 (queued behind A1)", closed.a2, 1, 0);
    if (closed.buildsOfA2 != 1) {
        std::printf("BUG A2: expected 1 build, got %d\n", closed.buildsOfA2);
        ++g_bugs;
    }
    if (!g_bugs) std::puts("PASS");
    return g_bugs ? 1 : 0;
}
