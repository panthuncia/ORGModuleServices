// The host services' device-free parts: the image registry, build requests without staged builds, and Present
// timings. Resources are stand-ins: the registry never touches them, so a shared_ptr that aliases an owner and
// a distinct address is enough.

#include <ORGModuleServices/Host/BuildRequests.h>
#include <ORGModuleServices/Host/ImageRegistry.h>
#include <ORGModuleServices/Host/PresentTimings.h>

#include <cassert>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace host = org::services::host;

struct Fatal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

host::HostHooks ThrowingHooks() {
    host::HostHooks hooks;
    hooks.fatal = [](std::string_view area, const std::string& message) { throw Fatal(std::string(area) + ": " + message); };
    return hooks;
}

// A stand-in resource: alive while owner is.
std::shared_ptr<org::Resource> StandIn(const std::shared_ptr<int>& owner, std::uintptr_t address) {
    return std::shared_ptr<org::Resource>(owner, reinterpret_cast<org::Resource*>(address));
}

bool Throws(auto&& body) {
    try {
        body();
    } catch (const Fatal&) {
        return true;
    }
    return false;
}

void TestImageRegistry() {
    host::ImageRegistry registry(ThrowingHooks());
    auto ownerA = std::make_shared<int>(1);
    auto ownerB = std::make_shared<int>(2);
    const auto a = StandIn(ownerA, 0x1000);
    const auto b = StandIn(ownerB, 0x2000);

    assert(!registry.Find(0));
    registry.Register(0x10, {.resource = a, .owner = "first", .name = "A"});
    auto found = registry.Find(0x10);
    assert(found && found->resource == a && found->owner == "first" && found->kind == host::ImageRegistry::Kind::Import);

    // The same resource again adds what its owner knows now; an Import kind keeps the old kind.
    registry.Register(0x10, {.resource = a, .name = "A2", .kind = host::ImageRegistry::Kind::Made});
    registry.Register(0x10, {.resource = a});
    found = registry.Find(0x10);
    assert(found && found->name == "A2" && found->owner == "first" && found->kind == host::ImageRegistry::Kind::Made);

    // A second live resource for one image is fatal, and the first stays.
    assert(Throws([&] { registry.Register(0x10, {.resource = b, .name = "B"}); }));
    assert(registry.Find(0x10)->resource == a);

    // Rekey moves the entry; the old image finds nothing.
    assert(registry.Rekey(0x10, 0x11));
    assert(!registry.Find(0x10) && registry.Find(0x11)->resource == a);
    assert(!registry.Rekey(0x10, 0x12));

    // A batch may move one resource into an image another left.
    registry.Register(0x20, {.resource = b, .name = "B"});
    assert(registry.RekeyAll({{0x11, 0x20}, {0x20, 0x21}}) == 2);
    assert(registry.Find(0x20)->resource == a && registry.Find(0x21)->resource == b);

    // A move onto another live resource is fatal.
    assert(Throws([&] { registry.Rekey(0x20, 0x21); }));

    // Retire forgets the resource.
    registry.Retire(b.get());
    assert(!registry.Find(0x21));

    // A resource that is gone is never found, and its image takes a new one.
    {
        auto ownerC = std::make_shared<int>(3);
        registry.Register(0x30, {.resource = StandIn(ownerC, 0x3000), .name = "C"});
        assert(registry.Find(0x30));
    }
    assert(!registry.Find(0x30));
    registry.Register(0x30, {.resource = b, .name = "B again"});
    assert(registry.Find(0x30)->resource == b);
}

void TestBuildRequests() {
    std::vector<std::string> order;
    bool inAdoption = false;
    int lateChanges = 0;
    host::BuildRequests::Desc desc;
    desc.builds = [] { return static_cast<org::services::StagedBuilds*>(nullptr); };
    desc.inAdoptionPoint = [&] { return inAdoption; };
    desc.lateChange = [&](std::string_view, const std::source_location&) -> std::shared_ptr<void> {
        ++lateChanges;
        return std::make_shared<int>(0);
    };
    host::BuildRequests requests(std::move(desc));

    // Before the first adoption point a request is made at once; with no staged builds its change runs then.
    requests.Ask({.change = [&] { order.push_back("early"); }}, "early");
    assert(order == std::vector<std::string>{"early"});

    requests.IssueAdoptionRequests();
    // Outside the adoption point requests are kept, in order.
    requests.Ask({.change = [&] { order.push_back("one"); }}, "one");
    requests.Ask({.structural = true, .change = [&] { order.push_back("two"); }}, "two");
    assert(order.size() == 1 && lateChanges == 1);
    // Inside it, a request is made at once.
    inAdoption = true;
    requests.Ask({.change = [&] { order.push_back("inside"); }}, "inside");
    assert(order.back() == "inside");
    inAdoption = false;
    requests.IssueAdoptionRequests();
    assert((order == std::vector<std::string>{"early", "inside", "one", "two"}));
    assert(!requests.Input());
}

void TestPresentTimings() {
    host::PresentTimings timings({.patiencePresents = 2});

    // A range before any epoch joins the next Present that submits one.
    timings.AddExternalRange({.name = "copy", .kind = host::RangeKind::Sub});
    assert(timings.OnPresent().empty());

    // Completions may come in any order, more than once an epoch, and before their Present.
    timings.OnEpochSubmitted(7, 1, 100);
    timings.OnEpochSubmitted(8, 2, 100);
    timings.OnCompletedFrame(8, {{.name = "b", .beginTick = 30, .endTick = 40, .ms = 1.0}}, 0.1);
    assert(timings.OnPresent().empty());
    timings.OnCompletedFrame(7, {{.name = "a", .beginTick = 10, .endTick = 20, .ms = 1.0}}, 0.1);
    timings.OnCompletedFrame(7, {{.name = "c", .beginTick = 15, .endTick = 25, .ms = 1.0}}, 0.1);
    auto done = timings.OnPresent();
    assert(done.size() == 1 && done[0].present == 1 && done[0].complete && done[0].Timed());
    assert(done[0].external.size() == 1 && done[0].external[0].name == "copy");
    assert(done[0].epochs.size() == 2 && done[0].epochs[0].id == 1 && done[0].epochs[0].ownerFrame == 100);
    assert(done[0].epochs[0].ranges.size() == 2 && done[0].epochs[1].ranges.size() == 1);

    // Overlapping ranges are counted once, and the span covers the gap.
    const auto times = host::TimesOf(done[0].epochs, host::Queue::Graphics, {host::RangeKind::Pass}, done[0].msPerTick);
    const auto equal = [](double a, double b) { return a - b < 1e-9 && b - a < 1e-9; };
    assert(times.items.size() == 3 && times.items[1].range->name == "c" && equal(times.items[1].selfMs, 0.5));
    assert(equal(times.busyMs, 2.5) && equal(times.spanMs, 3.0));

    // An epoch that never completes: its Present is handed on once patience runs out, and the ones behind it wait for it.
    timings.OnEpochSubmitted(9, 1, 101);
    assert(timings.OnPresent().empty());
    timings.OnEpochSubmitted(10, 1, 102);
    timings.OnCompletedFrame(10, {}, 0.1);
    assert(timings.OnPresent().empty());
    done = timings.OnPresent();
    assert(done.size() == 2 && !done[0].complete && done[1].complete && !done[1].Timed());

    // A late completion changes nothing.
    timings.OnCompletedFrame(9, {}, 0.1);
    assert(timings.OnPresent().empty());
}
}  // namespace

int main() {
    TestImageRegistry();
    TestBuildRequests();
    TestPresentTimings();
    return 0;
}
