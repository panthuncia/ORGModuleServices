#include <ORGModuleServices/Async/PublishedValue.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace {
using namespace org::async;

struct Number {
    Number(std::uint64_t a_value, std::atomic<int>* a_frees) : value(a_value), frees(a_frees) {}
    std::uint64_t value;
    std::atomic<int>* frees;
    ~Number() {
        if (frees)
            frees->fetch_add(1);
    }
};

// A value read in place stays while the read lives, also past publishes, and goes at the publish after the read ends.
void TestReadHoldsAcrossPublishes() {
    std::atomic<int> frees{0};
    PublishedValue<const Number> published;
    assert(!published.Read() && !published.Load());
    published.Publish(std::make_shared<const Number>(1, &frees));
    {
        const auto read = published.Read();
        assert(read && read->value == 1);
        published.Publish(std::make_shared<const Number>(2, &frees));
        published.Publish(std::make_shared<const Number>(3, &frees));
        assert(frees == 0 && read->value == 1 && published.Waiting() == 2);
        assert(published.Load()->value == 3);
    }
    published.Collect();
    assert(frees == 2 && published.Waiting() == 0);
    published.Publish(nullptr);
    published.Collect();
    assert(frees == 3 && !published.Load());
}

// A shared copy outlives the publication; the read that made it does not.
void TestShareKeepsTheValue() {
    std::atomic<int> frees{0};
    PublishedValue<const Number> published(std::make_shared<const Number>(7, &frees));
    const auto kept = published.Load();
    published.Publish(std::make_shared<const Number>(8, &frees));
    published.Collect();
    assert(frees == 0 && kept->value == 7);
}

// The first caller publishes what it makes; the others get that one and make nothing.
void TestLoadOrPublish() {
    std::atomic<int> frees{0}, made{0};
    PublishedValue<const Number> published;
    std::vector<std::thread> callers;
    std::vector<const Number*> got(4);
    for (int n = 0; n < 4; ++n)
        callers.emplace_back([&, n] {
            got[n] = published.LoadOrPublish([&] {
                made.fetch_add(1);
                return std::make_shared<const Number>(9, &frees);
            }).get();
        });
    for (auto& caller : callers)
        caller.join();
    assert(made == 1 && frees == 0);
    for (const auto* number : got)
        assert(number == published.Read().get());
}

// Readers on their own threads while two threads publish: what a read sees is live, and every replaced value goes.
void TestThreads() {
    std::atomic<int> frees{0};
    PublishedValue<const Number> published(std::make_shared<const Number>(0, &frees));
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int n = 0; n < 4; ++n)
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                const auto read = published.Read();
                assert(read && read->frees == &frees);
                const auto shared = published.Load();
                assert(shared && shared->frees == &frees);
            }
        });
    constexpr std::uint64_t kEach = 20000;
    std::vector<std::thread> publishers;
    for (int n = 0; n < 2; ++n)
        publishers.emplace_back([&] {
            for (std::uint64_t value = 1; value <= kEach; ++value)
                published.Publish(std::make_shared<const Number>(value, &frees));
        });
    for (auto& publisher : publishers)
        publisher.join();
    stop = true;
    for (auto& reader : readers)
        reader.join();
    published.Collect();
    assert(published.Waiting() == 0 && frees == static_cast<int>(2 * kEach));
}
}  // namespace

int main() {
    TestReadHoldsAcrossPublishes();
    TestShareKeepsTheValue();
    TestLoadOrPublish();
    TestThreads();
}
