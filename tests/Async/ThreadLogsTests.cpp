#include <ORGModuleServices/Async/ThreadLogs.h>

#include <array>
#include <atomic>
#include <cassert>
#include <functional>
#include <thread>
#include <vector>

namespace {
using namespace org::async;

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

struct Small {
    std::uint32_t thread = 0, number = 0;
};
struct Wide {
    std::array<std::uint64_t, 5> values{};
};

void InOrderWithBytes() {
    struct Tag;
    using Logs = ThreadLogs<Tag, Small, Wide>;
    constexpr std::uint32_t kMost = 5000;
    std::uint32_t chunks = 0;
    for (std::uint32_t i = 0; i < kMost; ++i) {
        if (i % 3) {
            chunks += Logs::Append(Small{7, i});
            continue;
        }
        // Some longer than a chunk.
        const std::vector<std::byte> bytes(i % 999 ? i % 100 : 40'000, static_cast<std::byte>(i));
        chunks += Logs::Append(Wide{{i, i, i, i, i}}, bytes);
    }
    assert(chunks > 10);
    std::uint32_t at = 0;
    const auto took = Logs::TakeAll([&]<class Record>(const Record& a_record, std::span<const std::byte> a_bytes) {
        if constexpr (std::is_same_v<Record, Small>) {
            assert(at % 3 && a_record.number == at && a_record.thread == 7 && a_bytes.empty());
        } else {
            assert(at % 3 == 0 && a_record.values[4] == at && a_bytes.size() == (at % 999 ? at % 100 : 40'000));
            for (const auto byte : a_bytes)
                assert(byte == static_cast<std::byte>(at));
        }
        ++at;
    });
    assert(took == kMost && at == kMost);
    assert(Logs::TakeAll([](const auto&, auto) { assert(false); }) == 0);
}

// The consumer comes between any two steps of an append, and an append between any two of the consumer's: each record comes out once, whole.
void EveryStep() {
    struct Tag;
    using Logs = BasicThreadLogs<Tag, Steps, Small>;
    std::uint32_t wrote = 0, read = 0;
    const auto append = [&] { (void)Logs::Append(Small{0, wrote++}); };
    const auto take = [&] {
        (void)Logs::TakeAll([&](const Small& a_record, auto) { assert(a_record.number == read++); });
    };
    for (int i = 0; i < 2000; ++i) {
        {
            AtStep at(i % 3, take);
            append();
        }
        {
            // Two: the last record of a chunk and the first of the next.
            AtStep at(i % 4, [&] { append(), append(); });
            take();
        }
        take();
        assert(read == wrote);
    }
}

// What comes after a mark waits for the next one, also when it goes on into new chunks.
void OnlyToTheMark() {
    struct Tag;
    using Logs = ThreadLogs<Tag, Small>;
    std::uint32_t wrote = 0, read = 0;
    for (int i = 0; i < 300; ++i) {
        for (int n = 0; n < i % 7; ++n)
            (void)Logs::Append(Small{0, wrote++});
        Logs::Mark();
        const auto marked = wrote;
        for (int n = 0; n < (i % 5) * 400; ++n)
            (void)Logs::Append(Small{0, wrote++});
        std::thread([&] { (void)Logs::Append(Small{1, 0}); }).join();
        std::size_t others = 0;
        const auto took = Logs::TakeMarked([&](const Small& a_record, auto) {
            if (a_record.thread)
                ++others;
            else
                assert(a_record.number == read++);
        });
        assert(read == marked && others == (i ? 1 : 0) && (took || !marked));
        assert(Logs::TakeMarked([](const auto&, auto) { assert(false); }) == 0);
    }
}

// What a thread logged is read after its end, and the next thread goes on with its log.
void OutlivesItsThread() {
    struct Tag;
    using Logs = ThreadLogs<Tag, Small>;
    constexpr std::uint32_t kThreads = 20, kEach = 900;
    std::vector<std::uint32_t> next(kThreads, 0);
    const auto take = [&] { (void)Logs::TakeAll([&](const Small& a_record, auto) { assert(a_record.number == next[a_record.thread]++); }); };
    for (std::uint32_t t = 0; t < kThreads; ++t) {
        std::thread([t] {
            for (std::uint32_t i = 0; i < kEach; ++i)
                (void)Logs::Append(Small{t, i});
        }).join();
        if (t % 3 == 0)
            take();
    }
    take();
    assert(Logs::Logs() == 1);
    for (const auto count : next)
        assert(count == kEach);
}

void ManyThreads() {
    struct Tag;
    using Logs = ThreadLogs<Tag, Small, Wide>;
    constexpr std::uint32_t kThreads = 6, kEach = 200'000;
    std::vector<std::uint32_t> next(kThreads, 0);
    std::atomic<std::uint32_t> done{0};
    std::vector<std::thread> threads;
    for (std::uint32_t t = 0; t < kThreads; ++t)
        threads.emplace_back([&, t] {
            for (std::uint32_t i = 0; i < kEach; ++i)
                if (i % 2)
                    (void)Logs::Append(Small{t, i});
                else
                    (void)Logs::Append(Wide{{t, i, i, i, i}});
            done.fetch_add(1);
        });
    const auto take = [&] {
        (void)Logs::TakeAll([&]<class Record>(const Record& a_record, auto) {
            if constexpr (std::is_same_v<Record, Small>)
                assert(a_record.number == next[a_record.thread]++);
            else
                assert(a_record.values[1] == next[a_record.values[0]]++ && a_record.values[1] == a_record.values[4]);
        });
    };
    while (done.load() < kThreads)
        take();
    for (auto& thread : threads)
        thread.join();
    take();
    for (const auto count : next)
        assert(count == kEach);
}
} // namespace

int main() {
    InOrderWithBytes();
    EveryStep();
    OnlyToTheMark();
    OutlivesItsThread();
    ManyThreads();
    return 0;
}
