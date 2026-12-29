// SlabPool with memory made up here: what a cache sees of its slabs, runs of slabs, kept slabs, the limit and failures. No device.

#include <ORGModuleServices/Memory/SlabPool.h>

#include <chrono>
#include <cstdio>
#include <mutex>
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
        return { true, 0.1, 0.1 };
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

void Settle(const memory::SlabPool& a_pool) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const auto figures = a_pool.Buffer().Figures();
        if ((figures.mappingBytes == 0 && figures.retiringBytes == 0) || std::chrono::steady_clock::now() > end) return;
        std::this_thread::yield();
    }
}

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

}  // namespace

int main() {
    OneGroup();
    RunsAndFailures();
    if (failures == 0) std::printf("SlabPool: all passed\n");
    return failures == 0 ? 0 : 1;
}
