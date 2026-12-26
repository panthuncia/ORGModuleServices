// Review round 4, area pgraph: the async state graph over random requests, checked against a list of versions. No device, one thread.
// The scheduler keeps the graph's own tasks in order and runs producers and callbacks in any order between them, as a pool may.
// Usage: pgraph_state_graph [seed] [cases]
// Exit: 0 pass, 1 bug, 2 the control or the setup is broken.
#include <ORGModuleServices/Async/StateGraph.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Graph = org::async::AsyncStateGraph;
using Result = Graph::ArtifactBuildResult;
using Context = Graph::ArtifactBuildContext;
using org::async::ArtifactReadiness;
using Clock = std::chrono::steady_clock;

class ShuffledScheduler final : public org::async::GraphScheduler {
    struct Work { Clock::time_point due; bool control = false; Task task; };
    struct Tasks final : org::async::TaskScope, std::enable_shared_from_this<Tasks> {
        ShuffledScheduler* owner;
        bool cancelled = false;
        std::deque<Work> queue;
        explicit Tasks(ShuffledScheduler* a_owner) : owner(a_owner) {}
        bool StopRequested() const noexcept override { return cancelled; }
        void Cancel() noexcept override { cancelled = true; }
        void Wait() const override { auto* self = const_cast<Tasks*>(this); while (self->RunOne()) {} }
        bool RunOne() {
            if (queue.empty()) return false;
            // The first control task that is due, and every other task that is.
            const auto now = Clock::now();
            std::vector<std::size_t> open;
            bool control = false;
            for (std::size_t i = 0; i < queue.size(); ++i) {
                if (queue[i].due > now || (queue[i].control && control)) continue;
                control |= queue[i].control;
                open.push_back(i);
            }
            std::size_t at = 0;
            if (open.empty()) {
                for (std::size_t i = 1; i < queue.size(); ++i) if (queue[i].due < queue[at].due) at = i;
                if (!cancelled) std::this_thread::sleep_until(queue[at].due);
            } else at = open[owner->random() % open.size()];
            auto task = std::move(queue[at].task);
            queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(at));
            if (!cancelled) task({[self = shared_from_this()] { return self->cancelled; }});
            return true;
        }
    };
    std::vector<std::weak_ptr<Tasks>> scopes;

public:
    std::mt19937_64 random;
    explicit ShuffledScheduler(std::uint64_t seed) : random(seed) {}
    org::async::Scope CreateScope(std::string_view) override {
        auto scope = std::make_shared<Tasks>(this);
        scopes.push_back(scope);
        return scope;
    }
    bool Dispatch(const org::async::Scope& scope, org::async::TaskClass cls, org::async::TaskDispatch, std::string_view name, Task task, org::async::TaskTraceMetadata) override {
        return DispatchAfter(scope, {}, cls, name, std::move(task));
    }
    bool DispatchAfter(const org::async::Scope& scope, Clock::duration delay, org::async::TaskClass cls, std::string_view, Task task) override {
        const auto own = std::dynamic_pointer_cast<Tasks>(scope);
        if (!own || own->owner != this || own->cancelled || cls.lane || cls.domain > 1) return false;
        own->queue.push_back({delay.count() ? Clock::now() + delay : Clock::time_point{}, cls.domain == 0, std::move(task)});
        return true;
    }
    // Runs up to `count` tasks, as the pool does while the host goes on.
    void Step(std::uint64_t count) {
        while (count-- > 0) for (std::size_t i = 0; i < scopes.size(); ++i) if (const auto scope = scopes[i].lock()) scope->RunOne();
    }
};

constexpr std::uint16_t kExactKinds = 3, kReplaceable = 5;

struct Version {
    Graph::ArtifactKey key;
    std::uint64_t revision = 0;
    std::vector<std::size_t> uses;  // earlier exact versions
    bool fails = false;             // its producer does
    bool dead = false;              // it or something it uses fails
    std::uint64_t payload = 0;
    Graph::ArtifactRequestResult posted;
    std::uint32_t builds = 0, reached = 0, ended = 0;
    bool awaited = false;
};

std::uint64_t Mix(std::uint64_t value, std::uint64_t next) { return (value ^ next) * 0x9E3779B97F4A7C15ull + (value >> 29); }
std::string Name(const Version& version) {
    return "k" + std::to_string(version.key.kind) + "." + std::to_string(version.key.primaryID) + "r" + std::to_string(version.revision);
}

// The case that runs, for the watchdog: a graph that never comes to rest is a failure with a seed, not a timeout.
std::atomic<std::uint64_t> g_seed{0}, g_requests{0}, g_case{0};

class Watchdog {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::jthread thread{[this](std::stop_token stop) {
        std::unique_lock lock(mutex);
        for (std::uint64_t before = ~0ull;;) {
            wake.wait_for(lock, stop, std::chrono::seconds(8), [] { return false; });
            if (stop.stop_requested()) return;
            const auto now = g_case.load();
            if (now == before) {
                std::printf("BUG pgraph-stategraph: expected a graph that comes to rest, got one that runs for ever (seed %llu, %llu requests; 0 requests: the cancel case)\n",
                    static_cast<unsigned long long>(g_seed.load()), static_cast<unsigned long long>(g_requests.load()));
                std::fflush(stdout);
                std::_Exit(1);
            }
            before = now;
        }
    }};
};

// The address of a dependency is cancelled while its consumer builds from it. The exact version stays: one build, and it is ready.
std::string CancelledInput() {
    g_requests = 0;
    ++g_case;
    auto scheduler = std::make_shared<ShuffledScheduler>(1);
    Graph graph(scheduler, "pgraph", {});
    const Graph::ArtifactKey input{0, 1, 0}, consumer{1, 1, 0};
    std::uint32_t builds = 0;
    Graph::ArtifactProducerRegistration producer;
    producer.producer = [&](const Context& context) {
        if (context.key == consumer) { ++builds; graph.Cancel(input); }
        return Result::Ready(org::async::ArtifactPayload::Make(std::make_shared<const std::uint64_t>(context.revision)));
    };
    graph.RegisterProducer(0, producer);
    graph.RegisterProducer(1, producer);
    const auto first = graph.PostRequest({input, 1}, false);
    graph.WaitIdle();
    const auto second = graph.PostRequest({consumer, 1, {org::async::Exact(first.Handle())}}, false);
    graph.WaitIdle();
    if (graph.Snapshot(second.version).readiness != ArtifactReadiness::GpuReady) return "a consumer whose input's address was cancelled is not ready";
    return builds == 1 ? "" : "a consumer whose input's address was cancelled was built " + std::to_string(builds) + " times";
}

// Empty when the graph did what the list says. `tamper`: one producer returns a wrong payload (the control).
std::string Run(std::uint64_t seed, std::uint32_t requests, bool tamper, std::string& trace, std::size_t& failures) {
    g_seed = seed;
    g_requests = requests;
    ++g_case;
    std::mt19937_64 random(seed);
    const auto pick = [&](std::uint64_t count) { return static_cast<std::uint32_t>(random() % count); };
    std::deque<Version> versions;
    std::map<std::pair<Graph::ArtifactKey, std::uint64_t>, std::size_t> byRevision;
    std::map<Graph::ArtifactKey, std::uint64_t> last, lastBuilt;
    std::string wrong;
    const auto fault = [&](std::string text) { if (wrong.empty()) wrong = std::move(text); };

    auto scheduler = std::make_shared<ShuffledScheduler>(seed ^ 0x5EED);
    org::async::StateGraphHooks<org::async::DefaultStateGraphTypes> hooks;
    for (std::uint16_t kind = 0; kind < kExactKinds; ++kind) hooks.artifactPolicies[kind].allowCoalescing = false;
    hooks.scheduling.domainCount = 2;
    hooks.producerDispatch = {org::async::TaskDispatch::Cpu, org::async::TaskDispatch::Cpu};
    Graph graph(scheduler, "pgraph", hooks);

    Graph::ArtifactProducerRegistration producer;
    producer.domain = 1;
    producer.producer = [&](const Context& context) {
        const auto found = byRevision.find({context.key, context.revision});
        if (found == byRevision.end()) { fault("a build of a revision nobody asked for"); return Result::Failure("unknown"); }
        auto& version = versions[found->second];
        ++version.builds;
        if (version.key.kind == kReplaceable) {
            auto& before = lastBuilt[version.key];
            if (version.revision < before) fault(Name(version) + " was built after revision " + std::to_string(before));
            before = version.revision;
        }
        if (context.dependencies.size() != version.uses.size())
            fault(Name(version) + " was built with " + std::to_string(context.dependencies.size()) + " dependencies, not " + std::to_string(version.uses.size()));
        std::uint64_t value = Mix(Mix(version.key.kind, version.key.primaryID), version.revision);
        for (const auto use : version.uses) {
            const auto& needed = versions[use];
            const auto at = std::find_if(context.dependencies.begin(), context.dependencies.end(), [&](const auto& dependency) { return dependency.key == needed.key; });
            const auto got = at == context.dependencies.end() ? nullptr : at->payload.template Get<std::uint64_t>();
            if (!got || at->Version() != needed.posted.version || *got != needed.payload) { fault(Name(version) + " was not built from " + Name(needed)); continue; }
            value = Mix(value, *got);
        }
        if (version.fails) return Result::Failure("planned");
        if (tamper && found->second == 0) ++value;
        return Result::Ready(org::async::ArtifactPayload::Make(std::make_shared<const std::uint64_t>(value)));
    };
    for (std::uint16_t kind = 0; kind < kExactKinds; ++kind) graph.RegisterProducer(kind, producer);
    graph.RegisterProducer(kReplaceable, producer);

    std::vector<Graph::ArtifactAwaiter> awaiters;
    const auto await = [&](std::size_t index) {
        auto& version = versions[index];
        if (version.awaited || version.key.kind == kReplaceable) return;
        version.awaited = true;
        trace += "await " + Name(version) + "; ";
        awaiters.push_back(graph.AwaitExact(version.posted.Handle(), ArtifactReadiness::GpuReady, 0, pick(2),
            [&, index](const Graph::ArtifactSnapshot& snapshot) {
                ++versions[index].reached;
                const auto got = snapshot.payload.Get<std::uint64_t>();
                if (snapshot.Version() != versions[index].posted.version || !got || *got != versions[index].payload) fault("the callback of " + Name(versions[index]) + " got something else");
            },
            [&, index](const Graph::ArtifactTermination& end) {
                ++versions[index].ended;
                if (end.version != versions[index].posted.version) fault("the end of " + Name(versions[index]) + " names another version");
            }));
    };

    for (std::uint32_t request = 0; request < requests; ++request) {
        const bool replaceable = pick(4) == 0;
        Version version;
        version.key = {replaceable ? kReplaceable : static_cast<std::uint16_t>(pick(kExactKinds)), pick(3), 0};
        version.revision = last[version.key] += 1 + pick(3);
        for (std::uint32_t n = versions.empty() ? 0 : pick(4); n-- > 0;) {
            const auto use = pick(4) ? versions.size() - 1 - pick(std::min<std::size_t>(versions.size(), 6)) : pick(versions.size());
            const auto& needed = versions[use];
            if (needed.key == version.key || needed.key.kind == kReplaceable) continue;
            // A replaceable one always succeeds, so that its last revision is what the graph must come to.
            if (replaceable && needed.dead) continue;
            if (std::any_of(version.uses.begin(), version.uses.end(), [&](std::size_t other) { return versions[other].key == needed.key; })) continue;
            version.uses.push_back(use);
        }
        version.fails = !replaceable && pick(10) == 0 && !(tamper && versions.empty());
        version.dead = version.fails;
        version.payload = Mix(Mix(version.key.kind, version.key.primaryID), version.revision);
        std::vector<Graph::ArtifactRequirement> requirements;
        trace += Name(version) + (version.fails ? " (fails)" : "") + " from {";
        for (const auto use : version.uses) {
            version.dead |= versions[use].dead;
            version.payload = Mix(version.payload, versions[use].payload);
            requirements.push_back(org::async::Exact(versions[use].posted.Handle()));
            trace += " " + Name(versions[use]);
        }
        trace += " }; ";
        const auto index = versions.size();
        versions.push_back(version);
        byRevision[{version.key, version.revision}] = index;
        Graph::ArtifactIntent intent;
        intent.key = version.key;
        intent.desiredRevision = version.revision;
        intent.requirements = std::move(requirements);
        if (replaceable) {
            std::vector<Graph::ArtifactIntent> intents;
            intents.push_back(std::move(intent));
            graph.PostIntents(std::move(intents));
        } else {
            versions[index].posted = graph.PostRequest(std::move(intent), false);
            if (!versions[index].posted || !versions[index].posted.Handle()) return "the request of " + Name(version) + " was refused";
        }
        if (pick(3) == 0) await(pick(versions.size()));
        if (pick(2)) { const auto count = pick(8); scheduler->Step(count); trace += "run " + std::to_string(count) + "; "; }
        if (pick(20) == 0) { graph.WaitIdle(); trace += "wait; "; }
        if (!wrong.empty()) return wrong;
    }
    graph.WaitIdle();
    for (std::size_t i = 0; i < versions.size(); ++i) if (pick(3) == 0) await(i);
    graph.WaitIdle();
    if (!wrong.empty()) return wrong;
    for (const auto& version : versions) {
        if (version.key.kind == kReplaceable) {
            if (version.builds > 1) return Name(version) + " was built " + std::to_string(version.builds) + " times";
            if (last[version.key] != version.revision) continue;
            const auto snapshot = graph.Snapshot(version.key);
            const auto got = snapshot.payload.Get<std::uint64_t>();
            if (snapshot.revision != version.revision || snapshot.readiness != ArtifactReadiness::GpuReady || !got || *got != version.payload)
                return "the graph came to rest at revision " + std::to_string(snapshot.revision) + " and not at " + Name(version);
            continue;
        }
        const auto snapshot = graph.Snapshot(version.posted.version);
        const auto got = snapshot.payload.Get<std::uint64_t>();
        failures += version.dead;
        if (version.dead ? snapshot.readiness != ArtifactReadiness::Failed : snapshot.readiness != ArtifactReadiness::GpuReady)
            return Name(version) + " ended in state " + std::to_string(static_cast<unsigned>(snapshot.readiness)) + (version.dead ? ", not failed" : ", not ready");
        if (!version.dead && (!got || *got != version.payload)) return Name(version) + " has a wrong payload";
        // A version whose dependency failed is never built.
        const std::uint32_t builds = version.dead && !version.fails ? 0 : 1;
        const bool blocked = version.fails && std::any_of(version.uses.begin(), version.uses.end(), [&](std::size_t use) { return versions[use].dead; });
        if (version.builds != (blocked ? 0 : builds)) return Name(version) + " was built " + std::to_string(version.builds) + " times";
        if (version.awaited && (version.reached != (version.dead ? 0u : 1u) || version.ended != (version.dead ? 1u : 0u)))
            return "the callbacks of " + Name(version) + " ran " + std::to_string(version.reached) + " and " + std::to_string(version.ended) + " times (ready, ended)";
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    spdlog::set_level(spdlog::level::off);  // the graph logs each planned failure
    const std::uint64_t seed = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 0x57A7E;
    const std::uint64_t cases = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1500;
    const auto end = Clock::now() + std::chrono::seconds(argc > 2 ? 3600 : 10);
    std::string trace;
    std::size_t failures = 0, failed = 0;
    std::uint64_t ran = 0;
    Watchdog watchdog;
    try {
        const auto cancelled = CancelledInput();
        if (!cancelled.empty()) std::printf("BUG pgraph-7: expected one build that ends ready, got: %s\n", cancelled.c_str());
        std::size_t seen = 0;
        for (std::uint64_t i = 1; i <= 30; ++i) seen += Run(i, 6, false, trace, failures).empty() && !Run(i, 6, true, trace, failures).empty();
        if (seen < 5) { std::printf("CONTROL broken: a wrong payload was seen in %zu of 30 cases\n", seen); return 2; }
        std::puts("CONTROL ok");
        for (; ran < cases && Clock::now() < end; ++ran) {
            trace.clear();
            const auto wrong = Run(seed + ran, 40, false, trace, failures);
            if (!wrong.empty() && ++failed <= 10)
                std::printf("BUG pgraph-stategraph: expected what the requests say, got (seed %llu) %.300s\n", static_cast<unsigned long long>(seed + ran), wrong.c_str());
        }
        std::printf("state graph: %zu of %llu cases failed, %zu failed versions checked\n", failed, static_cast<unsigned long long>(ran), failures);
        if (!failed) return cancelled.empty() ? 0 : 1;
        for (std::uint32_t few = 1; few <= 12; ++few)
            for (std::uint64_t i = 0; i < 200 && Clock::now() < end + std::chrono::seconds(5); ++i) {
                trace.clear();
                if (const auto wrong = Run(seed + i, few, false, trace, failures); !wrong.empty()) {
                    std::printf("  small case (seed %llu, %u requests): %.300s\n    %.1500s\n", static_cast<unsigned long long>(seed + i), few, wrong.c_str(), trace.c_str());
                    return 1;
                }
            }
    } catch (const std::exception& error) {
        std::printf("SETUP failed: %s\n", error.what());
        return 2;
    }
    return 1;
}
