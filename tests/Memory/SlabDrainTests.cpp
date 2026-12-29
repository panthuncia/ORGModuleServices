// SlabDrain against a cache made up here: its entries come and go at random, its counts arrive frames late as a GPU's do. CPU only.

#include <ORGModuleServices/Memory/SlabDrain.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>

namespace memory = org::services::memory;

namespace {

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what);
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

using Need = memory::SlabDrain::Need;

// Asks for a slab when room is short, once per slab on its way.
void Growth() {
    memory::SlabDrain drain({ .slabs = 8, .settleTicks = 3, .quietTicks = 2 });
    Need need{ .room = 150 };
    CHECK(drain.Plan({ &need, 1 }, 1, 0, false).missing[0] == 150);
    need.coming = 200;
    CHECK(drain.Plan({ &need, 1 }, 2, 0, false).missing[0] == 0);
    drain.Open(0, 0, 100);
    drain.Open(1, 0, 100);
    need.coming = 0;
    CHECK(drain.Plan({ &need, 1 }, 3, 0, false).missing[0] == 0);
    drain.SetLive(0, 70);
    CHECK(drain.Plan({ &need, 1 }, 4, 1, false).missing[0] == 20);
}

// A slab too many goes after the settle time, once a count from after its closing shows it empty for the quiet time.
void Shrinking() {
    memory::SlabDrain drain({ .slabs = 4, .settleTicks = 3, .quietTicks = 2 });
    for (std::uint32_t slab = 0; slab < 3; ++slab) drain.Open(slab, 0, 100);
    drain.SetLive(0, 60);
    drain.SetLive(1, 10);
    drain.SetLive(2, 20);
    const Need need{ .room = 50 };
    std::uint64_t tick = 1;
    for (; tick < 4; ++tick) CHECK(drain.Plan({ &need, 1 }, tick, tick - 1, false).closed.empty());
    CHECK(drain.Plan({ &need, 1 }, tick, tick - 1, false).closed == std::vector<std::uint32_t>{ 1 });
    CHECK(drain.IsClosing(1));
    const std::uint64_t closed = tick;
    drain.SetLive(1, 0);
    // Counts from the closing tick or before prove nothing.
    for (++tick; tick < closed + 8; ++tick) CHECK(drain.Plan({ &need, 1 }, tick, closed, false).empty.empty());
    CHECK(drain.Plan({ &need, 1 }, tick, closed + 1, false).empty.empty());
    ++tick;
    CHECK(drain.Plan({ &need, 1 }, tick, closed + 2, false).empty.empty());
    ++tick;
    CHECK(drain.Plan({ &need, 1 }, tick, closed + 3, false).empty == std::vector<std::uint32_t>{ 1 });
    CHECK(!drain.IsClosing(1) && !drain.IsOpen(1));
}

// A slab more than a quarter full stays, unless memory is short. Demand opens a closing slab again before it asks for a new one.
void KeepAndReopen() {
    memory::SlabDrain drain({ .slabs = 4, .settleTicks = 1, .quietTicks = 2 });
    drain.Open(0, 0, 100);
    drain.Open(1, 0, 100);
    drain.SetLive(0, 40);
    drain.SetLive(1, 30);
    Need need{ .room = 20 };
    for (std::uint64_t tick = 1; tick < 10; ++tick) CHECK(drain.Plan({ &need, 1 }, tick, tick, false).closed.empty());
    CHECK(drain.Plan({ &need, 1 }, 10, 10, true).closed == std::vector<std::uint32_t>{ 1 });
    need.room = 60;
    const auto& changes = drain.Plan({ &need, 1 }, 11, 11, false);
    CHECK(changes.reopened == std::vector<std::uint32_t>{ 1 } && changes.missing[0] == 0 && drain.IsOpen(1));

    // Without reopening, demand asks for a new one.
    memory::SlabDrain once({ .slabs = 4, .settleTicks = 0, .quietTicks = 2, .reopens = false });
    once.Open(0, 0, 100);
    once.Open(1, 0, 100);
    need.room = 20;
    CHECK(once.Plan({ &need, 1 }, 1, 1, false).closed.size() == 1);
    need.room = 150;
    CHECK(once.Plan({ &need, 1 }, 2, 2, false).missing[0] == 50);
}

// Groups don't share room.
void Groups() {
    memory::SlabDrain drain({ .slabs = 4, .groups = 2, .settleTicks = 0, .quietTicks = 1 });
    drain.Open(0, 0, 100);
    drain.Open(1, 0, 100);
    drain.Open(2, 1, 10);
    drain.SetLive(2, 8);
    const Need needs[2] = { { .room = 50 }, { .room = 5 } };
    const auto& changes = drain.Plan(needs, 1, 1, false);
    CHECK(changes.closed.size() == 1 && changes.closed[0] == 1);
    CHECK(changes.missing[0] == 0 && changes.missing[1] == 3);
    CHECK(drain.Figures(1).live == 8 && drain.Figures(0).closing == 1);
}

// A slab the owner vacates goes when it is empty, whatever its group needs, and what is in it asks for no room elsewhere.
void Vacated() {
    memory::SlabDrain drain({ .slabs = 3, .groups = 2, .settleTicks = 0, .quietTicks = 2 });
    drain.Open(0, 0, 100);
    drain.Open(1, 0, 100);
    drain.SetLive(0, 90);
    drain.SetLive(1, 80);
    drain.Vacate(1, 5);
    const Need needs[2] = { { .room = 10 }, { .room = 50 } };
    const auto quiet = [&](std::uint64_t tick, std::uint64_t counted) {
        const auto& changes = drain.Plan(needs, tick, counted, false);
        return changes.closed.empty() && changes.reopened.empty() && changes.missing[0] == 0 ? changes.empty.size() : 99;
    };
    CHECK(quiet(6, 6) == 0 && drain.Figures(0).capacity == 100 && drain.Figures(0).closingLive == 0);
    const Need more[2] = { { .room = 50 }, { .room = 50 } };
    const auto& changes = drain.Plan(more, 7, 7, false);
    CHECK(changes.reopened.empty() && changes.missing[0] == 40);
    drain.SetLive(1, 0);
    CHECK(quiet(8, 5) == 0);  // counted before it closed
    CHECK(quiet(9, 9) == 0 && quiet(10, 10) == 0 && quiet(11, 11) == 1);
    drain.Open(1, 1, 100);  // the other group's now
    CHECK(quiet(12, 12) == 0 && drain.Figures(1).capacity == 100 && drain.IsOpen(1));
}

// A cache with random load. entriesPerUnit: how many entries stand behind each unit of the counts. The drain never sees them.
struct Cache {
    static constexpr std::uint32_t kSlabs = 32, kUnits = 256, kLag = 4, kProtected = 3;
    struct Slab {
        bool mapped = false, open = false;
        std::uint32_t live = 0;
        std::uint64_t lastLive = 0;  // the last tick anything was live, for what frames in flight may still read
    };
    std::vector<Slab> slabs = std::vector<Slab>(kSlabs);
    std::deque<std::vector<std::uint32_t>> counts;  // by tick, kLag of them on their way
    std::deque<std::vector<bool>> given;            // what the GPU may hand out, a tick after the CPU says so
    std::deque<std::pair<std::uint64_t, std::uint32_t>> arriving;
    std::uint32_t live = 0;
};

void Model(std::uint32_t a_seed) {
    std::mt19937 random(a_seed);
    memory::SlabDrain drain({ .slabs = Cache::kSlabs, .settleTicks = 20, .quietTicks = 4 });
    Cache cache;
    std::vector<bool> open(Cache::kSlabs, false);
    std::uint32_t target = 0, peak = 0, refused = 0;
    std::uint64_t released = 0;
    for (std::uint64_t tick = 1; tick < 6000; ++tick) {
        // The CPU's side: memory arrives a few ticks after it was asked for.
        while (!cache.arriving.empty() && cache.arriving.front().first <= tick) {
            const std::uint32_t slab = cache.arriving.front().second;
            cache.arriving.pop_front();
            CHECK(cache.slabs[slab].live == 0);
            cache.slabs[slab].mapped = true;
            drain.Open(slab, 0, Cache::kUnits);
            open[slab] = true;
        }
        std::uint64_t countedAt = 0;
        if (cache.counts.size() >= Cache::kLag) {
            countedAt = tick - Cache::kLag;
            for (std::uint32_t slab = 0; slab < Cache::kSlabs; ++slab) drain.SetLive(slab, cache.counts.front()[slab]);
            cache.counts.pop_front();
        }
        const Need need{ .room = 1024, .coming = cache.arriving.size() * Cache::kUnits };
        const auto& changes = drain.Plan({ &need, 1 }, tick, countedAt, tick / 500 % 2 != 0);
        for (const auto slab : changes.closed) open[slab] = false;
        for (const auto slab : changes.reopened) open[slab] = true;
        for (const auto slab : changes.empty) {
            // Nothing live, and no frame in flight that could have read it.
            CHECK(cache.slabs[slab].live == 0 && tick - cache.slabs[slab].lastLive > Cache::kProtected);
            CHECK(!open[slab]);
            cache.slabs[slab].mapped = false;
            ++released;
        }
        std::uint64_t missing = changes.missing[0];
        for (std::uint32_t slab = 0; slab < Cache::kSlabs && missing != 0; ++slab) {
            const bool coming = std::ranges::any_of(cache.arriving, [&](const auto& entry) { return entry.second == slab; });
            if (cache.slabs[slab].mapped || coming) continue;
            cache.arriving.push_back({ tick + 1 + random() % 2, slab });
            missing -= std::min<std::uint64_t>(missing, Cache::kUnits);
        }
        std::ranges::sort(cache.arriving);
        cache.given.push_back(open);

        // The GPU's side: a tick behind. Its counts come first, then it moves what closing slabs hold, lets go and hands out.
        std::vector<std::uint32_t> counts(Cache::kSlabs);
        for (std::uint32_t slab = 0; slab < Cache::kSlabs; ++slab) {
            counts[slab] = cache.slabs[slab].live;
            if (cache.slabs[slab].live != 0) cache.slabs[slab].lastLive = tick;
        }
        cache.counts.push_back(counts);
        if (cache.given.size() < 2) continue;
        const auto may = cache.given.front();
        cache.given.pop_front();
        const auto take = [&](std::uint32_t units) {
            for (std::uint32_t slab = 0; slab < Cache::kSlabs && units != 0; ++slab) {
                if (!may[slab]) continue;
                CHECK(cache.slabs[slab].mapped);
                const std::uint32_t taken = std::min(units, Cache::kUnits - cache.slabs[slab].live);
                cache.slabs[slab].live += taken;
                cache.live += taken;
                units -= taken;
            }
            return units;
        };
        for (std::uint32_t slab = 0; slab < Cache::kSlabs; ++slab) {
            if (may[slab] || cache.slabs[slab].live == 0) continue;
            const std::uint32_t moved = std::min(cache.slabs[slab].live, 32u);
            const std::uint32_t left = take(moved);
            cache.slabs[slab].live -= moved - left;
            cache.live -= moved - left;
        }
        if (random() % 400 == 0) target = random() % (Cache::kSlabs * Cache::kUnits / 2);
        if (cache.live < target) refused += take(std::min(target - cache.live, 128u));
        for (std::uint32_t step = 0; step < 16 && cache.live > target; ++step) {
            auto& slab = cache.slabs[random() % Cache::kSlabs];
            const std::uint32_t gone = std::min({ slab.live, 32u, cache.live - target });
            slab.live -= gone;
            cache.live -= gone;
        }
        peak = std::max(peak, cache.live);
    }
    CHECK(refused == 0);  // the room covers what is asked for until a slab arrives
    CHECK(released > 2);
    CHECK(peak > 2000);
}

// Ten times the entries behind the same slabs: the same decisions, in the same time. Returns the best time of a few rounds.
double Cost(std::uint64_t a_entriesPerSlab, std::uint64_t& a_decisions) {
    double best = 1e9;
    for (int round = 0; round < 7; ++round) {
        std::mt19937 random(7);
        memory::SlabDrain drain({ .slabs = 256, .groups = 4, .settleTicks = 5 });
        std::vector<bool> here(256, false);
        a_decisions = 0;
        const auto start = std::chrono::steady_clock::now();
        for (std::uint64_t tick = 1; tick < 3000; ++tick) {
            for (std::uint32_t slab = 0; slab < 256; ++slab) {
                const std::uint64_t live = random() % 8;
                drain.SetLive(slab, drain.IsOpen(slab) ? live * a_entriesPerSlab / 16 : 0);
            }
            std::vector<Need> needs(4, Need{ .room = a_entriesPerSlab * (8 + tick / 200 % 2 * 24) });
            const auto& changes = drain.Plan(needs, tick, tick, false);
            for (const auto slab : changes.empty) here[slab] = false;
            a_decisions = a_decisions * 31 + changes.closed.size() + 7 * changes.reopened.size() + 49 * changes.empty.size();
            for (std::uint32_t group = 0; group < 4; ++group) {
                std::uint64_t missing = changes.missing[group];
                for (std::uint32_t slab = group; slab < 256 && missing != 0; slab += 4) {
                    if (here[slab]) continue;
                    here[slab] = true;
                    drain.Open(slab, group, a_entriesPerSlab);
                    missing -= std::min(missing, a_entriesPerSlab);
                }
            }
        }
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    return best;
}

void CostFollowsSlabs() {
    std::uint64_t few = 0, many = 0;
    const double fewMs = Cost(1600, few), manyMs = Cost(16000, many);
    std::printf("256 slabs, per tick: %.2f us with 1600 entries a slab, %.2f us with 16000\n", fewMs / 3.0, manyMs / 3.0);
    CHECK(few == many);
    CHECK(manyMs < fewMs * 2.0);
}

}  // namespace

int main() {
    Growth();
    Shrinking();
    KeepAndReopen();
    Groups();
    Vacated();
    for (std::uint32_t seed = 1; seed <= 20; ++seed) Model(seed);
    CostFollowsSlabs();
    if (failures == 0) std::printf("SlabDrain: all passed\n");
    return failures == 0 ? 0 : 1;
}
