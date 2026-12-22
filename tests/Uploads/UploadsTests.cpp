// Owned rows and content owners: bound descriptors' owners travel with a row, and the owners of uploaded ranges are
// replaced, kept and sealed as ranges are rewritten. CPU only.

#include <ORGModuleServices/ContentOwners.h>
#include <ORGModuleServices/OwnedRows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>

#define CHECK(...)                                                                      \
    do {                                                                                \
        if (!(__VA_ARGS__)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
            return __LINE__;                                                            \
        }                                                                               \
    } while (false)

namespace {

using org::services::ContentOwners;
using org::services::DescriptorIndex;
using org::services::OwnedBinding;
using org::services::OwnedRow;

struct Row {
    std::uint32_t value = 0;
    DescriptorIndex texture, sampler;
};

// A host binding type with its own invalid index, as a descriptor service might have.
struct HostBinding {
    static constexpr std::uint32_t kInvalid = 0xFFFFu;
    std::uint32_t index = kInvalid;
    std::shared_ptr<const void> owner;
    bool pending = false;
    explicit operator bool() const { return index != kInvalid; }
};

std::shared_ptr<const void> Owner() { return std::make_shared<int>(0); }

int TestOwnedRow() {
    OwnedRow<Row> row(Row{.value = 7});
    CHECK(row.Plain().value == 7 && row.Owners().empty());
    // No descriptor: nothing written, no owner kept.
    CHECK(!row.Bind(&Row::texture, OwnedBinding{}));
    CHECK(row.Plain().texture.Value() == 0 && row.Owners().empty());
    const auto texture = Owner();
    CHECK(row.Bind(&Row::texture, OwnedBinding{.index = 12, .owner = texture}));
    CHECK(row.Plain().texture.Value() == 12 && row.Owners().size() == 1 && row.Owners()[0] == texture);
    // A binding with no owner writes the index and keeps nothing.
    CHECK(row.Bind(&Row::sampler, OwnedBinding{.index = 3}));
    CHECK(row.Plain().sampler.Value() == 3 && row.Owners().size() == 1);
    // Unbinding writes the sentinel and keeps the owner until the row goes.
    row.Unbind(&Row::texture, DescriptorIndex::Sentinel(~0u));
    CHECK(row.Plain().texture.Value() == ~0u && row.Owners().size() == 1);
    CHECK(row.Bytes() == &row.Plain() && OwnedRow<Row>::kBytes == sizeof(Row));
    return 0;
}

int TestHostBinding() {
    OwnedRow<Row, HostBinding> row;
    CHECK(!row.Bind(&Row::texture, HostBinding{}));
    CHECK(!row.Bind(&Row::texture, HostBinding{.index = HostBinding::kInvalid, .owner = Owner()}));
    CHECK(row.Owners().empty());
    // Index 0 is valid for this host, and UINT32_MAX would be too.
    CHECK(row.Bind(&Row::texture, HostBinding{.index = 0, .owner = Owner()}));
    CHECK(row.Bind(&Row::sampler, HostBinding{.index = UINT32_MAX, .owner = Owner()}));
    CHECK(row.Plain().sampler.Value() == UINT32_MAX && row.Owners().size() == 2);
    return 0;
}

// Seals by holding the owners in a vector, and counts the calls.
struct CountingSeal {
    int calls = 0;
    std::size_t lastOwners = 0;
    ContentOwners::Seal Fn() {
        return [this](std::vector<std::shared_ptr<const void>> owners) -> std::shared_ptr<const void> {
            ++calls;
            lastOwners = owners.size();
            return std::make_shared<std::vector<std::shared_ptr<const void>>>(std::move(owners));
        };
    }
};

int TestContentOwners() {
    ContentOwners content;
    CountingSeal seal;
    const int target = 0, other = 0;
    // Nothing set: no snapshot, no seal.
    CHECK(!content.Snapshot(seal.Fn()) && seal.calls == 0);
    // Plain bytes into an empty set change nothing.
    content.Set(&target, 0, 16, {});
    CHECK(!content.Snapshot(seal.Fn()) && seal.calls == 0);

    const std::vector a{Owner(), Owner()};
    content.Set(&target, 0, 16, a);
    const auto first = content.Snapshot(seal.Fn());
    CHECK(first && seal.calls == 1 && seal.lastOwners == 2);
    // No change: the same snapshot, no new seal.
    CHECK(content.Snapshot(seal.Fn()) == first && seal.calls == 1);
    // The same range rewritten with the same owners is no change.
    content.Set(&target, 0, 16, a);
    CHECK(content.Snapshot(seal.Fn()) == first && seal.calls == 1);

    // Another target's range does not overlap.
    const std::vector b{Owner()};
    content.Set(&other, 0, 16, b);
    CHECK(content.Snapshot(seal.Fn()) != first && seal.calls == 2 && seal.lastOwners == 3);

    // Plain bytes over part of a's range leave the rest of it, and a's owners with that: the last snapshot still holds them all.
    content.Set(&target, 8, 4, {});
    CHECK(content.Snapshot(seal.Fn()) && seal.calls == 2);
    content.Set(&target, 32, 4, b);
    CHECK(content.Snapshot(seal.Fn()) && seal.calls == 3 && seal.lastOwners == 4); // a's once each

    // A range over the front of a later one.
    const std::vector c{Owner()};
    content.Set(&target, 30, 4, c);
    CHECK(content.Snapshot(seal.Fn()) && seal.calls == 4 && seal.lastOwners == 5);

    const auto counts = content.TakeCounts();
    CHECK(counts.ranges == 5 && counts.owners == 5 && counts.snapshotsMade == 4);
    CHECK(content.TakeCounts().snapshotsMade == 0);
    return 0;
}

using Owners = std::vector<std::shared_ptr<const void>>;

// The two lists of the snapshot a change makes. Both empty when no owner came or went since the last one, which then stands.
ContentOwners::Lists ListsOf(ContentOwners& content) {
    ContentOwners::Lists lists;
    content.Snapshot([&](ContentOwners::Lists made) -> std::shared_ptr<const void> {
        lists = std::move(made);
        return std::make_shared<int>(0);
    });
    return lists;
}
bool Same(Owners a, Owners b) {
    std::ranges::sort(a);
    std::ranges::sort(b);
    return a == b;
}

// A row bound again with one new texture: the next snapshot names the old one only to keep it for work that still reads it.
int TestReplacedBinding() {
    ContentOwners content;
    const int target = 0;
    const auto texture = Owner(), sampler = Owner(), next = Owner();
    const auto bind = [&](const std::shared_ptr<const void>& bound) {
        OwnedRow<Row> row;
        row.Bind(&Row::texture, OwnedBinding{.index = 1, .owner = bound});
        row.Bind(&Row::sampler, OwnedBinding{.index = 2, .owner = sampler});
        content.Set(&target, 0, OwnedRow<Row>::kBytes, row.Owners());
    };
    bind(texture);
    auto lists = ListsOf(content);
    CHECK(Same(lists.active, {texture, sampler}) && lists.retiring.empty());
    bind(next);
    lists = ListsOf(content);
    CHECK(Same(lists.active, {next, sampler}));
    CHECK(Same(lists.retiring, {texture})); // not the sampler, which the bytes still name
    // One snapshot only, though nothing changes any more.
    lists = ListsOf(content);
    CHECK(Same(lists.active, {next, sampler}) && lists.retiring.empty());
    lists = ListsOf(content);
    CHECK(lists.active.empty() && lists.retiring.empty());
    content.Set(&target, 64, 4, Owners{next});
    lists = ListsOf(content);
    CHECK(Same(lists.active, {next, next, sampler}) && lists.retiring.empty());
    // Replaced and bound again before a snapshot saw it.
    bind(texture);
    bind(next);
    bind(texture);
    lists = ListsOf(content);
    CHECK(Same(lists.active, {texture, next, sampler}) && lists.retiring.empty());
    return 0;
}

// A plain write over one field of an owned row. Which field each owner is for is not known, so all of them stay while any byte of the
// row does.
int TestPartialOverwrite() {
    ContentOwners content;
    const int target = 0;
    std::weak_ptr<const void> texture, sampler;
    {
        OwnedRow<Row> row;
        const auto a = Owner(), b = Owner();
        texture = a;
        sampler = b;
        row.Bind(&Row::texture, OwnedBinding{.index = 1, .owner = a});
        row.Bind(&Row::sampler, OwnedBinding{.index = 2, .owner = b});
        content.Set(&target, 16, OwnedRow<Row>::kBytes, row.Owners());
    }
    const auto held = [&](const ContentOwners::Lists& lists) { return Same(lists.active, {texture.lock(), sampler.lock()}) && lists.retiring.empty(); };
    content.Set(&target, 16, 4, {}); // Row::value
    CHECK(held(ListsOf(content)));
    content.Set(&target, 20, 4, {}); // Row::texture: the bytes left are the sampler's
    CHECK(ListsOf(content).active.empty());
    const auto other = Owner();
    content.Set(&target, 64, 4, Owners{other}); // a change elsewhere, so a snapshot without them could be made
    CHECK(ListsOf(content).active.size() == 3 && !texture.expired() && !sampler.expired());
    // The middle of a row, by another row: both ends stay, with one list between them.
    const auto wide = Owner();
    content.Set(&target, 128, 16, Owners{wide});
    content.Set(&target, 132, 8, Owners{other});
    CHECK(Same(ListsOf(content).active, {texture.lock(), sampler.lock(), other, other, wide}));
    content.Set(&target, 128, 4, {});
    CHECK(ListsOf(content).active.empty());
    content.Set(&target, 140, 4, {});
    auto lists = ListsOf(content);
    CHECK(Same(lists.active, {texture.lock(), sampler.lock(), other, other}) && Same(lists.retiring, {wide}));
    // The row's last bytes: its owners go with them, after one more snapshot.
    content.Set(&target, 24, 4, {});
    lists = ListsOf(content);
    CHECK(Same(lists.active, {other, other}) && Same(lists.retiring, {texture.lock(), sampler.lock()}));
    lists = {};
    content.Set(&target, 64, 4, {});
    (void)ListsOf(content);
    CHECK(texture.expired() && sampler.expired());
    return 0;
}

// What checking that 10,000 bound versions may still be used costs: one list rebuilt and checked whole, against chunks shared between
// snapshots, of which only the changed ones are. Prints the figures and checks only the answers.
int TestDependencyCheckTiming() {
    // Stands for ORG's BackingVersion: a state read through a pointer, beside the payload that owns the memory.
    struct Version {
        std::shared_ptr<const void> memory, resource;
        std::atomic<std::uint8_t> state{0};
    };
    using List = std::vector<std::shared_ptr<const Version>>;
    constexpr std::size_t kCount = 10'000, kChunk = 128, kChanged = 64;
    std::vector<std::shared_ptr<Version>> versions;
    std::vector<std::unique_ptr<std::array<char, 200>>> spread; // so the versions do not lie side by side
    std::minstd_rand random(1);
    for (std::size_t i = 0; i < kCount; ++i) {
        versions.push_back(std::make_shared<Version>());
        spread.push_back(std::make_unique<std::array<char, 200>>());
    }
    std::ranges::shuffle(versions, random);
    const auto usable = [](const List& list) { return std::ranges::all_of(list, [](const auto& version) { return version->state.load(std::memory_order_acquire) <= 1; }); };
    const auto chunkOf = [&](std::size_t first) {
        return std::make_shared<const List>(versions.begin() + static_cast<std::ptrdiff_t>(first), versions.begin() + static_cast<std::ptrdiff_t>((std::min)(first + kChunk, kCount)));
    };
    using Chunks = std::vector<std::shared_ptr<const List>>;
    Chunks chunks;
    for (std::size_t first = 0; first < kCount; first += kChunk) chunks.push_back(chunkOf(first));
    bool every = true;
    // The median of the rounds, in microseconds. Cold: the caches hold something else first, as after a frame's other work.
    std::vector<std::uint64_t> other((std::size_t{128} << 20) / sizeof(std::uint64_t));
    const auto time = [&](auto&& work, bool cold = false) {
        const std::size_t count = cold ? 15 : 400;
        std::vector<double> rounds;
        for (std::size_t round = 0; round < count; ++round) {
            if (cold)
                for (std::size_t i = 0; i < other.size(); i += 8) other[i] += round;
            const auto start = std::chrono::steady_clock::now();
            every = work() && every;
            rounds.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }
        std::ranges::sort(rounds);
        return rounds[count / 2];
    };
    const List flat(versions.begin(), versions.end());
    const auto flatRebuild = [&] {
        const List list(versions.begin(), versions.end());
        return usable(list);
    };
    const auto chunkedCheck = [&] { return std::ranges::all_of(chunks, [&](const auto& chunk) { return usable(*chunk); }); };
    // kChanged changed rows, in as many chunks as they fall in, or together.
    const auto rebuild = [&](bool scattered, bool cold) {
        return time([&, scattered] {
            Chunks next = chunks;
            std::vector<std::uint8_t> changed(chunks.size());
            for (std::size_t i = 0; i < kChanged; ++i) changed[(scattered ? random() % kCount : i) / kChunk] = 1;
            bool good = true;
            for (std::size_t i = 0; i < next.size(); ++i)
                if (changed[i]) {
                    next[i] = chunkOf(i * kChunk);
                    good = usable(*next[i]) && good;
                }
            return good;
        }, cold);
    };
    for (const bool cold : {false, true})
        std::printf("%zu dependencies, %s caches, median us: flat check %.1f, flat rebuild and check %.1f; chunks of %zu: check all %.1f, "
                    "rebuild and check for %zu changed rows %.1f together, %.1f scattered\n",
            kCount, cold ? "cold" : "warm", time([&] { return usable(flat); }, cold), time(flatRebuild, cold), kChunk, time(chunkedCheck, cold),
            kChanged, rebuild(false, cold), rebuild(true, cold));
    CHECK(every);
    versions[kCount / 2]->state = 3;
    CHECK(!usable(flat) && !usable(*chunks[kCount / 2 / kChunk]) && usable(*chunks[0]));
    return 0;
}

int TestSealMayReturnNull() {
    ContentOwners content;
    content.Set(nullptr, 0, 4, std::vector{Owner()});
    CHECK(!content.Snapshot([](std::vector<std::shared_ptr<const void>>) { return std::shared_ptr<const void>(); }));
    // The change was taken: the null snapshot stays until the next change.
    int calls = 0;
    CHECK(!content.Snapshot([&](std::vector<std::shared_ptr<const void>>) {
        ++calls;
        return std::shared_ptr<const void>(std::make_shared<int>(0));
    }));
    CHECK(calls == 0);
    return 0;
}

} // namespace

int main() {
    if (const int line = TestOwnedRow())
        return line;
    if (const int line = TestHostBinding())
        return line;
    if (const int line = TestContentOwners())
        return line;
    if (const int line = TestReplacedBinding())
        return line;
    if (const int line = TestPartialOverwrite())
        return line;
    if (const int line = TestDependencyCheckTiming())
        return line;
    if (const int line = TestSealMayReturnNull())
        return line;
    std::puts("ORGUploadsTests passed");
    return 0;
}
