#include <ORGModuleServices/Async/ReplayPool.h>

#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace {
using namespace org::async;

struct Snapshot {
    std::uint64_t position = 0;  // the source position it holds
};

struct Spare : ReplaySpare {
    std::uint64_t caughtUp = 0;
};

struct Traits {
    using Payload = std::uint64_t;  // the position the owner last brought it to
    using Spare = ::Spare;
    static void CatchUp(Snapshot& a_snapshot, const Snapshot& a_source, Spare& a_spare) {
        a_spare.caughtUp = a_source.position - a_snapshot.position;
        a_snapshot.position = a_source.position;
    }
};

using Pool = ReplayPool<Snapshot, Traits>;
const auto kReach = [](const Pool::Entry& a_entry) { return a_entry.snapshot->position; };

// Take grows while every snapshot is held, then picks the free one that is the furthest on.
void TestTakeNearest() {
    Pool pool;
    auto first = pool.Take(kReach);
    assert(first.grew && first.index == 0);
    pool[0].snapshot->position = 5;
    std::shared_ptr<const Snapshot> held = pool[0].snapshot;
    auto second = pool.Take(kReach);
    assert(second.grew && second.index == 1);
    pool[1].snapshot->position = 9;
    held.reset();
    auto third = pool.Take(kReach);
    assert(!third.grew && third.index == 1 && third.finished == Pool::Finished::None);
}

// A spare whose job was never run is run by the owner when it takes the entry; a job that finds it claimed does nothing.
void TestSpareRunByOwner() {
    Pool pool;
    pool.Take(kReach);
    auto first = pool[0].snapshot;
    pool.Take(kReach);  // index 1, since index 0 is held
    first.reset();
    auto source = std::make_shared<Snapshot>(Snapshot{12});
    std::function<void()> parked;
    const auto spare = pool.DispatchSpare(
        0, source, false, [](const Pool::Entry&) { return std::optional<std::uint64_t>(0); }, [](Pool::Entry&, Spare&) {},
        [&](std::function<void()> a_job) {
            parked = std::move(a_job);
            return true;
        });
    assert(spare && spare->index == 1 && Pool::Busy(pool[1]));
    std::shared_ptr<const Snapshot> held = pool[0].snapshot;  // only entry 1 is free
    const auto taken = pool.Take(kReach);
    assert(taken.index == 1 && taken.finished == Pool::Finished::RunHere);
    assert(pool[1].snapshot->position == 12 && pool[1].spare->caughtUp == 12 && !pool[1].source);
    parked();  // claimed by the owner: nothing happens
    assert(pool[1].spare->caughtUp == 12);
}

// A job on another thread: the owner waits for it when it takes the entry.
void TestSpareOnThread() {
    Pool pool;
    pool.Take(kReach);
    pool.Take(kReach);
    std::thread worker;
    pool.DispatchSpare(
        0, std::make_shared<Snapshot>(Snapshot{3}), true, [](const Pool::Entry&) { return std::optional<std::uint64_t>(0); },
        [](Pool::Entry&, Spare&) {},
        [&](std::function<void()> a_job) {
            worker = std::thread(std::move(a_job));
            return true;
        });
    std::shared_ptr<const Snapshot> held = pool[0].snapshot;
    const auto taken = pool.Take(kReach);
    assert(taken.index == 1 && taken.finished != Pool::Finished::None);
    assert(pool[1].snapshot->position == 3);
    worker.join();
}

// Trim keeps the free entries that are the furthest on, and never a held or busy one.
void TestTrim() {
    Pool pool;
    for (std::uint64_t n = 0; n < 5; ++n) {
        std::vector<std::shared_ptr<const Snapshot>> holds;
        for (std::size_t i = 0; i < pool.size(); ++i)
            holds.push_back(pool[i].snapshot);
        pool[pool.Take(kReach).index].snapshot->position = n;
    }
    assert(pool.size() == 5);
    std::shared_ptr<const Snapshot> held = pool[0].snapshot;
    assert(pool.Trim(2, kReach) == 2);
    assert(pool.size() == 3 && pool[0].snapshot == held);
    assert(pool[1].snapshot->position == 3 && pool[2].snapshot->position == 4);
}
}  // namespace

int main() {
    TestTakeNearest();
    TestSpareRunByOwner();
    TestSpareOnThread();
    TestTrim();
}
