// SlabPool with memory made up here: what a cache sees of its slabs, runs of slabs, kept slabs, the limit and failures. SlabRanges against
// a list of what it gave out. No device.

#include <ORGModuleServices/Memory/SlabPool.h>
#include <ORGModuleServices/Memory/SlabRanges.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <thread>

// The device half is not in this test.
org::SlabBuffer::SlabBuffer(const org::SlabBufferDesc& a_desc) : SlabBuffer(a_desc, nullptr) {}

namespace memory = org::services::memory;
using State = memory::SlabPool::State;

namespace {

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (a_ok) return;
    std::printf("FAIL line %d: %s\n", a_line, a_what);
    ++failures;
}

#define CHECK(x) Check((x), #x, __LINE__)

class FakeMemory final : public org::SlabMemory {
public:
    Given Give(org::SlabRun) override {
        std::scoped_lock lock(mutex);
        if (failures != 0) return --failures, Given{};
        return { true, 0.1 };
    }
    void Take(org::SlabRun) override {}
    void AfterEveryQueue(std::function<void()> a_then) override { a_then(); }
    const std::shared_ptr<org::Buffer>& Resource() const override { return resource; }
    bool OnDemand() const override { return true; }
    std::mutex mutex;
    int failures = 0;
    std::shared_ptr<org::Buffer> resource;
};

constexpr std::uint32_t kSlab = 1u << 20;

void Settle(const org::SlabBuffer& a_buffer) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const auto figures = a_buffer.Figures();
        if ((figures.mappingBytes == 0 && figures.retiringBytes == 0) || std::chrono::steady_clock::now() > end) return;
        std::this_thread::yield();
    }
}

void Settle(const memory::SlabPool& a_pool) { Settle(a_pool.Buffer()); }

memory::SlabPool::Desc Desc(std::uint32_t a_slabs) {
    memory::SlabPool::Desc desc;
    desc.buffer = { .name = "test", .limitBytes = std::uint64_t{ a_slabs } * kSlab, .slabBytes = kSlab };
    desc.settleTicks = 2;
    desc.quietTicks = 2;
    desc.retryTicks = 5;
    return desc;
}

void OneGroup() {
    auto desc = Desc(6);
    desc.groups = { { 1, 100 } };
    memory::SlabPool pool(desc, std::make_shared<FakeMemory>());
    pool.Keep(2);
    Settle(pool);
    std::uint64_t room = 150;
    CHECK(pool.Update({ &room, 1 }, 1, 0, false));
    CHECK(pool.StateOf(0) == State::Kept && pool.StateOf(1) == State::Kept && pool.StateOf(2) == State::None);
    Settle(pool);
    CHECK(pool.Update({ &room, 1 }, 2, 0, false));
    CHECK(pool.StateOf(2) == State::Open && pool.StateOf(3) == State::Open && pool.StateOf(4) == State::None);
    CHECK(!pool.Update({ &room, 1 }, 3, 0, false) && !pool.Full());
    // More than the limit holds: what there is, and Full.
    room = 1000;
    CHECK(!pool.Update({ &room, 1 }, 4, 0, false) && pool.Full());
    Settle(pool);
    CHECK(pool.Update({ &room, 1 }, 5, 0, false));
    CHECK(pool.StateOf(5) == State::Open && pool.Figures(0).capacity == 400);
    // Less is needed: closed after the settle time, released once a later count shows them empty.
    room = 50;
    for (std::uint64_t tick = 6; tick < 20; ++tick) pool.Update({ &room, 1 }, tick, tick - 1, false), Settle(pool);
    CHECK(!pool.Full() && !pool.Draining());
    CHECK(pool.StateOf(2) == State::Open && pool.StateOf(3) == State::None && pool.StateOf(5) == State::None && pool.StateOf(0) == State::Kept);
    CHECK(pool.Buffer().Figures().mappedBytes == 3ull * kSlab);
    CHECK(pool.Report(0, 0, 0.0).has_value() && !pool.Report(0, 0, 10.0).has_value() && pool.Report(0, 0, 61.0).has_value());
}

void RunsAndFailures() {
    auto desc = Desc(8);
    desc.groups = { { 1, 10 }, { 3, 1 } };
    auto device = std::make_shared<FakeMemory>();
    memory::SlabPool pool(desc, device);
    std::uint64_t room[2] = { 5, 2 };
    device->failures = 1;
    pool.Update(room, 1, 0, false);
    Settle(pool);
    pool.Update(room, 2, 0, false);  // the first of three requests failed
    CHECK(pool.StateOf(0) == State::None && pool.StateOf(1) == State::Open && pool.StateOf(4) == State::Open && pool.GroupOf(4) == 1);
    CHECK(pool.Full() && pool.Buffer().Figures().failedSlabs == 1);
    for (std::uint64_t tick = 3; tick < 7; ++tick) pool.Update(room, tick, 0, false);
    CHECK(pool.Buffer().Figures().mappingBytes == 0 && pool.StateOf(0) == State::None);
    pool.Update(room, 7, 0, false);  // the wait is over
    Settle(pool);
    pool.Update(room, 8, 0, false);
    CHECK(pool.StateOf(0) == State::Open && pool.GroupOf(0) == 0 && !pool.Full());
    // A run goes as a whole.
    room[1] = 0;
    pool.SetLive(1, 1);
    for (std::uint64_t tick = 9; tick < 24; ++tick) pool.Update(room, tick, tick - 1, false), Settle(pool);
    CHECK(pool.StateOf(4) == State::None && pool.StateOf(1) == State::Open);
    CHECK(pool.Buffer().Figures().mappedBytes == 4ull * kSlab);
}

/** @brief Short runs at the end leave the long ones their place, and get theirs when no long one fits any more. */
void TwoLengths() {
    auto desc = Desc(8);
    desc.groups = { { 4, 1, { .every = 4 } }, { 1, 10, { .atTheEnd = true } } };
    memory::SlabPool pool(desc, std::make_shared<FakeMemory>());
    std::uint64_t room[2] = { 1, 10 }, tick = 0;
    const auto next = [&] { pool.Update(room, ++tick, 0, false), Settle(pool), pool.Update(room, ++tick, 0, false); };
    next();
    CHECK(pool.StateOf(0) == State::Open && pool.StateOf(7) == State::Open && pool.GroupOf(7) == 1);
    CHECK(!pool.CanGet(0) && pool.CanGet(1) && !pool.Full());
    room[0] = 2, room[1] = 20;
    next();
    CHECK(pool.Full() && pool.StateOf(6) == State::Open && pool.StateOf(4) == State::None);
    room[1] = 40;
    next();
    CHECK(pool.StateOf(4) == State::Open && !pool.CanGet(1));
}

/** @brief Which slabs have memory, so that a range outside them shows. */
class WatchedMemory final : public org::SlabMemory {
public:
    Given Give(org::SlabRun a_run) override { return here[a_run.first] = true, Given{ true, 0.0 }; }
    void Take(org::SlabRun a_run) override { here[a_run.first] = false; }
    void AfterEveryQueue(std::function<void()> a_then) override { a_then(); }
    const std::shared_ptr<org::Buffer>& Resource() const override { return resource; }
    bool OnDemand() const override { return true; }
    std::array<std::atomic<bool>, 8> here{};
    std::shared_ptr<org::Buffer> resource;
};

void Ranges() {
    constexpr std::uint32_t kUnit = 1024, kPerSlab = kSlab / kUnit;
    auto device = std::make_shared<WatchedMemory>();
    memory::SlabRanges ranges(Desc(8), kUnit, device);
    std::map<std::uint32_t, std::uint32_t> taken;
    std::mt19937 random(11);
    std::uint64_t tick = 0;
    std::uint32_t used = 0, refused = 0, most = 0;
    const auto next = [&] { ranges.Update(++tick, false), Settle(ranges.Buffer()); };
    CHECK(!ranges.Allocate(5) && ranges.Buffer().Figures().mappedBytes == 0);
    // Fills up, breathes, then empties.
    for (std::uint32_t step = 0; step < 6000; ++step) {
        const bool grow = random() % 100 < (step < 2000 ? 70u : step < 4000 ? 50u : 25u);
        if (grow) {
            const std::uint32_t units = 1 + random() % (random() % 50 == 0 ? kPerSlab : 60);
            if (const auto first = ranges.Allocate(units)) {
                const auto after = taken.lower_bound(*first);
                CHECK(after == taken.end() || *first + units <= after->first);
                CHECK(after == taken.begin() || std::prev(after)->first + std::prev(after)->second <= *first);
                for (std::uint32_t slab = *first / kPerSlab; slab <= (*first + units - 1) / kPerSlab; ++slab) CHECK(device->here[slab]);
                taken[*first] = units;
                used += units;
            } else ++refused;
        } else if (!taken.empty()) {
            auto it = std::next(taken.begin(), random() % taken.size());
            ranges.Free(it->first, it->second);
            used -= it->second;
            taken.erase(it);
        }
        CHECK(ranges.UsedUnits() == used);
        most = std::max(most, used);
        if (step % 4 == 0) next();
        if (step % 100 == 0) for (const auto& [first, units] : taken) CHECK(device->here[first / kPerSlab] && device->here[(first + units - 1) / kPerSlab]);
    }
    CHECK(most > 2 * kPerSlab && refused != 0);
    for (const auto& [first, units] : taken) ranges.Free(first, units);
    for (int i = 0; i < 12; ++i) next();
    CHECK(ranges.UsedUnits() == 0 && ranges.Buffer().Figures().mappedBytes == 0);
    // It comes back, and the longest range has its place.
    CHECK(!ranges.Allocate(ranges.MostUnits()));
    next(), next();
    CHECK(ranges.Allocate(ranges.MostUnits()) == 0u);
}

}  // namespace

int main() {
    OneGroup();
    RunsAndFailures();
    TwoLengths();
    Ranges();
    if (failures == 0) std::printf("SlabPool: all passed\n");
    return failures == 0 ? 0 : 1;
}
