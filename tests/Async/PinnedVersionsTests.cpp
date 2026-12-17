#include <ORGModuleServices/Async/PagedArray.h>
#include <ORGModuleServices/Async/PinnedVersions.h>
#include <ORGModuleServices/Async/SingleConsumerInbox.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace {
using namespace org::async;

// What a thread does at its next step, set by the test. Each thread has its own.
thread_local std::function<void()>* g_atStep = nullptr;
struct Steps {
    static void At() {
        if (auto* step = std::exchange(g_atStep, nullptr))
            (*step)();
    }
};
// The n-th step the thread comes to runs a_do, once.
struct AtStep {
    AtStep(int a_step, std::function<void()> a_do) : left(a_step), action(std::move(a_do)) {
        step = [this] {
            if (left-- == 0)
                action();
            else
                g_atStep = &step;
        };
        g_atStep = &step;
    }
    ~AtStep() { g_atStep = nullptr; }
    int left;
    std::function<void()> action, step;
};

struct Number {
    std::uint64_t value = 0;
    bool freed = false;  // told apart from a live one without touching freed memory
};

struct Owner {
    PinnedVersion<Number, Steps> current;
    Retired<Number*, Steps> retired;
    std::vector<std::unique_ptr<Number>> all;
    Number* last = nullptr;
    void Publish(std::uint64_t a_value) {
        all.push_back(std::make_unique<Number>(Number{a_value}));
        Number* next = all.back().get();
        const auto epoch = current.Publish(next);
        if (last)
            retired.Add(epoch, last);
        last = next;
        Collect();
    }
    void Collect() {
        retired.Collect([](Number*&& a_old) { a_old->freed = true; });
    }
};

// The owner publishes twice and frees at each place where a reader can be held up while it pins. What the reader then has is never freed
// while the pin lives, and goes after it.
void TestReaderHeldAtEachStep() {
    for (int step = 0; step < 2; ++step) {
        Owner owner;
        owner.Publish(1);
        {
            AtStep hold(step, [&] {
                owner.Publish(2);
                owner.Publish(3);
            });
            const auto version = owner.current.Read();
            assert(version && !version->freed && version->value == 3);
            owner.Publish(4);
            owner.Publish(5);
            assert(!version->freed && version->value == 3);
            // Once its epoch is in the slot the reader keeps what it could have loaded, also when it loads a later version.
            assert(owner.all[0]->freed == (step == 0));
        }
        owner.Collect();
        for (const auto& number : owner.all)
            assert(number->freed == (number->value != 5));
    }
}

// A reader pins between the owner's publish and its count: it may have the new version or, from before, the old one.
void TestReaderWhileOwnerPublishes() {
    Owner owner;
    owner.Publish(1);
    std::atomic<int> phase{0};
    std::thread reader([&] {
        const auto before = owner.current.Read();
        phase = 1;
        while (phase.load() != 2)
            std::this_thread::yield();
        assert(before->value == 1 && !before->freed);
        phase = 3;
    });
    while (phase.load() != 1)
        std::this_thread::yield();
    {
        AtStep hold(0, [&] {
            const auto version = owner.current.Read();
            assert(version->value == 2 && !version->freed);
        });
        owner.Publish(2);
    }
    owner.Publish(3);
    assert(!owner.all[0]->freed);
    phase = 2;
    reader.join();
    owner.Collect();
    assert(owner.all[0]->freed && owner.all[1]->freed && !owner.all[2]->freed);
}

// A pin inside another keeps what the outer one keeps, and its end doesn't end the outer one's.
void TestNestedPins() {
    Owner owner;
    owner.Publish(1);
    {
        const auto outer = owner.current.Read();
        owner.Publish(2);
        {
            const auto inner = owner.current.Read();
            assert(inner->value == 2);
            owner.Publish(3);
            assert(!inner->freed);
        }
        owner.Collect();
        assert(outer->value == 1 && !outer->freed);
    }
    owner.Collect();
    assert(owner.all[0]->freed && owner.all[1]->freed);
}

template <class T>
concept CanNew = requires { new T(); };
static_assert(!std::is_copy_constructible_v<ReaderEpochs::Pin> && !std::is_move_constructible_v<ReaderEpochs::Pin> && !CanNew<ReaderEpochs::Pin>);
static_assert(!std::is_copy_constructible_v<PinnedVersion<Number>::Reader> && !std::is_move_constructible_v<PinnedVersion<Number>::Reader>);
static_assert(!std::is_default_constructible_v<PinnedVersion<Number>::Reader>);

// A paged array against one that is copied whole: a version under a pin stays as it was, whatever came after it, and pages are used again.
void TestPagedVersions() {
    using Array = PagedArray<std::uint32_t, 16>;
    struct Version {
        Array::View view;
        std::vector<std::uint32_t> expected;
    };
    Array array;
    PinnedVersion<Version> current;
    Retired<std::unique_ptr<Version>> retired;
    std::unique_ptr<Version> last;
    std::vector<std::uint32_t> model;
    std::mt19937 random(7);
    const auto publish = [&] {
        auto next = std::make_unique<Version>(Version{array.Seal(), model});
        // Edits that come before the version is out belong to the next one, and may not give its pages away.
        for (unsigned n = random() % 3; n && !model.empty(); --n) {
            const auto at = random() % model.size();
            array.Edit(at) = model[at] = random();
        }
        const auto epoch = current.Publish(next.get());
        if (last)
            retired.Add(epoch, std::move(last));
        last = std::move(next);
        retired.Collect([](auto&&) {});
        array.Published(epoch);
    };
    const auto equal = [](const Version& a_version) {
        assert(a_version.view.size() == a_version.expected.size());
        for (std::size_t n = 0; n < a_version.expected.size(); ++n)
            assert(a_version.view[n] == a_version.expected[n]);
    };
    publish();
    for (unsigned round = 0; round < 400; ++round) {
        const auto held = current.Read();
        for (unsigned step = random() % 6; step; --step) {
            if (random() % 8 == 0 && model.size() < 2000) {
                array.Grow(model.size() + 1 + random() % 40, 9);
                model.resize(array.size(), 9);
            }
            for (unsigned n = random() % 20; n && !model.empty(); --n) {
                const auto at = random() % model.size();
                array.Edit(at) = model[at] = random();
            }
            publish();
            equal(*current.Read());
        }
        equal(*held);
    }
    const auto uses = array.Uses();
    assert(uses.pages < uses.current * 8);
}

// Readers on their own threads while the owner publishes: a version is whole for as long as it is pinned.
void TestThreads() {
    using Array = PagedArray<std::uint64_t, 8>;
    Array array;
    array.Grow(256, 0);
    PinnedVersion<Array::View> current;
    Retired<std::unique_ptr<Array::View>> retired;
    std::unique_ptr<Array::View> last;
    const auto publish = [&] {
        auto next = std::make_unique<Array::View>(array.Seal());
        const auto epoch = current.Publish(next.get());
        if (last)
            retired.Add(epoch, std::move(last));
        last = std::move(next);
        retired.Collect([](auto&&) {});
        array.Published(epoch);
    };
    publish();
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int n = 0; n < 4; ++n)
        readers.emplace_back([&] {
            std::uint64_t seen = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const auto view = current.Read();
                const auto value = (*view)[0];
                assert(value >= seen);
                seen = value;
                for (std::size_t at = 0; at < view->size(); ++at)
                    assert((*view)[at] == value);
            }
        });
    for (std::uint64_t value = 1; value <= 20000; ++value) {
        for (std::size_t at = 0; at < array.size(); ++at)
            array.Edit(at) = value;
        publish();
    }
    stop = true;
    for (auto& reader : readers)
        reader.join();
}

void TestInbox() {
    SingleConsumerInbox<std::unique_ptr<int>> inbox;
    assert(inbox.Empty() && inbox.TakeAll([](auto&&) { assert(false); }) == 0);
    for (int n = 0; n < 5; ++n)
        inbox.Push(std::make_unique<int>(n));
    int expected = 0;
    // What the consumer pushes waits for its next call.
    assert(inbox.TakeAll([&](std::unique_ptr<int> a_value) {
        assert(*a_value == expected++);
        inbox.Push(std::make_unique<int>(100));
    }) == 5);
    assert(!inbox.Empty());

    SingleConsumerInbox<std::pair<int, int>> shared;
    std::vector<std::thread> threads;
    constexpr int kThreads = 4, kEach = 50000;
    for (int thread = 0; thread < kThreads; ++thread)
        threads.emplace_back([&, thread] {
            for (int n = 0; n < kEach; ++n)
                shared.Push({thread, n});
        });
    int next[kThreads] = {};
    for (std::size_t taken = 0; taken < std::size_t{kThreads} * kEach;)
        taken += shared.TakeAll([&](std::pair<int, int> a_value) { assert(next[a_value.first]++ == a_value.second); });
    for (auto& thread : threads)
        thread.join();
    assert(shared.Empty());
}
}  // namespace

int main() {
    TestReaderHeldAtEachStep();
    TestReaderWhileOwnerPublishes();
    TestNestedPins();
    TestPagedVersions();
    TestThreads();
    TestInbox();
}
