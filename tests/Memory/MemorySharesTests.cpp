// MemoryShares against pretend clients: three caches whose contents get old, and textures that fit what they hold to the allowance. CPU only.

#include <ORGModuleServices/Memory/MemoryShares.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <random>
#include <string>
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

constexpr std::uint64_t kMiB = 1ull << 20;
constexpr double kFrame = 1.0 / 60.0;

// Contents in pieces, the longest unused first. What it lets go is empty at once and gone after a moment.
struct Cache {
    std::shared_ptr<memory::MemoryShares::Client> client;
    double pace = 1024.0;  // MiB a second
    struct Piece {
        double usedAt;
        std::uint64_t bytes;
    };
    std::deque<Piece> pieces;
    std::deque<Piece> leaving;  // since when
    std::uint64_t inUse = 0;
    std::uint64_t letGo = 0;
    double youngest = 1.0e9;  // age of what it let go, at the least
    double budget = 0.0;

    std::uint64_t Idle(double a_now, double a_age) const {
        std::uint64_t bytes = 0;
        for (const Piece& piece : pieces) bytes += a_now - piece.usedAt >= a_age ? piece.bytes : 0;
        return bytes;
    }
    std::uint64_t Held() const {
        std::uint64_t bytes = inUse;
        for (const Piece& piece : pieces) bytes += piece.bytes;
        for (const Piece& piece : leaving) bytes += piece.bytes;
        return bytes;
    }
    void Frame(double a_now, std::uint64_t a_idleMs) {
        const double age = static_cast<double>(a_idleMs) / 1000.0;
        budget = std::min(budget + pace * kFrame, pace * 0.1);
        while (!pieces.empty() && a_now - pieces.front().usedAt >= age && budget > 0.0) {
            youngest = std::min(youngest, a_now - pieces.front().usedAt);
            letGo += pieces.front().bytes;
            budget -= static_cast<double>(pieces.front().bytes) / kMiB;
            leaving.push_back({ a_now, pieces.front().bytes });
            pieces.pop_front();
        }
        while (!leaving.empty() && a_now - leaving.front().usedAt > 0.3) leaving.pop_front();
        memory::MemoryFigures figures{ .held = Held(), .idle = Idle(a_now, 0.5) };
        for (const Piece& piece : leaving) figures.leaving += piece.bytes;
        figures.busy = !pieces.empty() && a_now - pieces.front().usedAt >= age;
        client->Report(figures);
    }
};

struct World {
    memory::BudgetTarget target;
    memory::MemoryShares shares;
    std::vector<Cache> caches;
    std::shared_ptr<memory::MemoryShares::Client> textures;
    std::uint64_t texturesHeld = 0, texturesWant = 0, other = 0, budget = 0;
    double now = 100.0;
    std::uint64_t mostUse = 0;

    explicit World(std::uint32_t a_caches) : shares(target) {
        target.SetPercent(memory::BudgetTarget::kHighestPercent);
        caches.resize(a_caches);
        for (std::uint32_t i = 0; i < a_caches; ++i) caches[i].client = shares.Register({ .name = "cache " + std::to_string(i) });
        textures = shares.Register({ .name = "textures", .flexible = true, .minimumShare = 0.02f });
    }
    std::uint64_t Use() const {
        std::uint64_t bytes = other + texturesHeld;
        for (const Cache& cache : caches) bytes += cache.Held();
        return bytes;
    }
    std::uint64_t Idle(double a_age) const {
        std::uint64_t bytes = 0;
        for (const Cache& cache : caches) bytes += cache.Idle(now, a_age);
        return bytes;
    }
    std::uint64_t LetGo() const {
        std::uint64_t bytes = 0;
        for (const Cache& cache : caches) bytes += cache.letGo;
        return bytes;
    }
    std::uint64_t Allowed() const { return std::min(texturesWant, shares.Allowance().value_or(texturesWant)); }
    void Frame() {
        now += kFrame;
        for (Cache& cache : caches) cache.Frame(now, shares.IdleMs());
        // As the policy does: down at once, up at a rate.
        const std::uint64_t allowed = Allowed();
        texturesHeld = texturesHeld > allowed ? allowed : std::min(allowed, texturesHeld + 4 * kMiB);
        textures->Report({ .held = texturesHeld, .missing = texturesWant - texturesHeld });
        shares.Update(Use(), budget, now);
        mostUse = std::max(mostUse, Use());
    }
    // Pieces of 1 MiB that were last used evenly over the last a_seconds.
    void Fill(std::uint64_t a_mibEach, double a_seconds) {
        for (Cache& cache : caches) {
            for (std::uint64_t i = 0; i < a_mibEach; ++i) cache.pieces.push_back({ now - a_seconds * (1.0 - static_cast<double>(i) / static_cast<double>(a_mibEach)), kMiB });
        }
    }
};

// With room for all, nobody is asked for anything, and the textures' allowance is what the others leave.
void Plenty() {
    World world(3);
    world.budget = 12000 * kMiB;
    world.other = 2000 * kMiB;
    world.texturesWant = 500 * kMiB;
    world.Fill(1000, 50.0);
    std::uint64_t lowest = ~0ull;
    for (int i = 0; i < 300; ++i) {
        world.Frame();
        CHECK(!world.shares.Short() && world.shares.IdleMs() == 60000);
        lowest = std::min(lowest, *world.shares.Allowance());
    }
    CHECK(world.LetGo() == 0);
    CHECK(world.texturesHeld == world.texturesWant);
    // All idle memory counts as room.
    CHECK(lowest > 8900 * kMiB && *world.shares.Allowance() < 9100 * kMiB);
}

// The budget falls by and by: idle contents go before textures give up anything, the oldest first whichever cache has them.
void Order() {
    World world(3);
    world.budget = 8000 * kMiB;
    world.other = 2000 * kMiB;
    world.texturesWant = world.texturesHeld = 500 * kMiB;
    for (Cache& cache : world.caches) cache.inUse = 500 * kMiB;
    world.Fill(1000, 55.0);
    // One has only what was used of late.
    for (auto& piece : world.caches[2].pieces) piece.usedAt = world.now - 5.0;
    bool texturesGave = false;
    for (int i = 0; i < 60 * 60; ++i) {
        world.budget -= world.budget > 4000 * kMiB ? 2 * kMiB : 0;
        // All that is idle now stays so; what is in use stays in use.
        const std::uint64_t before = world.LetGo();
        world.Frame();
        if (world.LetGo() != before) {
            // None keeps what is more than one step older than what another lets go.
            const double age = static_cast<double>(world.shares.IdleMs()) / 1000.0;
            for (const Cache& cache : world.caches) CHECK(cache.youngest >= age * 0.99);
        }
        if (world.Allowed() < world.texturesWant && !texturesGave) {
            texturesGave = true;
            CHECK(world.Idle(6.0) < 32 * kMiB);
        }
        CHECK(world.Use() <= world.budget + 64 * kMiB || world.Idle(5.5) == 0);
    }
    CHECK(texturesGave);
    CHECK(world.Idle(2.0) == 0);
    // Then what is left goes to the textures: in the end 4,000 less the reserve of 384 (BudgetTarget::Reserve) and 3,500 in use.
    CHECK(world.texturesHeld > 90 * kMiB && world.texturesHeld < 136 * kMiB);
}

// A little too much: one step is enough and no second follows while the caches are still at it, however slow they are.
void AskedOnce(double a_pace) {
    World world(3);
    world.other = 3000 * kMiB;
    world.texturesWant = world.texturesHeld = 200 * kMiB;
    world.Fill(1000, 58.0);
    for (Cache& cache : world.caches) cache.pace = a_pace;
    // 6,200 in use; the limit is 5,980 and the aim 5,850. A step to 30 s frees up to 1,500.
    world.budget = 6500 * kMiB;
    for (int i = 0; i < 60 * 9; ++i) world.Frame();  // shorter than the calm time
    std::printf("asked once, %.0f MiB a second: age %.1f s, let go %llu MiB\n", a_pace, static_cast<double>(world.shares.IdleMs()) / 1000.0, static_cast<unsigned long long>(world.LetGo() / kMiB));
    CHECK(world.shares.IdleMs() == 30000);
    CHECK(world.LetGo() >= 350 * kMiB);
    CHECK(world.texturesHeld == world.texturesWant);
}

// Memory that stays just too small, with contents that get old and new ones coming all the time: nothing goes back and forth.
void Steady(std::uint32_t a_seed) {
    std::mt19937 random(a_seed);
    World world(3);
    world.other = 3000 * kMiB;
    world.texturesWant = 300 * kMiB;
    world.budget = 5200 * kMiB + random() % 1500 * kMiB;
    for (Cache& cache : world.caches) cache.inUse = 300 * kMiB;
    world.Fill(300, 30.0);
    int changes = 0, falls = 0, allowanceTurns = 0;
    std::uint64_t idleMs = world.shares.IdleMs(), held = 0;
    int direction = 0;
    for (int i = 0; i < 60 * 600; ++i) {
        // The view moves on: 10 MiB a second fall out of use in each cache, and as much comes in.
        if (i % 6 == 0) {
            for (Cache& cache : world.caches) cache.pieces.push_back({ world.now, kMiB });
        }
        world.Frame();
        if (i < 60 * 60) continue;
        if (world.shares.IdleMs() != idleMs) {
            ++changes;
            falls += world.shares.IdleMs() < idleMs ? 1 : 0;
        }
        idleMs = world.shares.IdleMs();
        const int now = world.texturesHeld > held + kMiB ? 1 : world.texturesHeld + kMiB < held ? -1 : 0;
        if (now != 0) {
            allowanceTurns += now == -direction ? 1 : 0;
            direction = now;
            held = world.texturesHeld;
        }
    }
    std::printf("steady %u: budget %llu MiB, %d changes of the age in 9 minutes (%d down), textures turned %d times, age %.0f s, use %llu\n", a_seed,
        static_cast<unsigned long long>(world.budget / kMiB), changes, falls, allowanceTurns, static_cast<double>(idleMs) / 1000.0, static_cast<unsigned long long>(world.Use() / kMiB));
    CHECK(changes <= 6);
    CHECK(allowanceTurns <= 2);
}

// Others take it all: the textures keep their share. When memory comes back the age rises again, one step in each calm time, and the textures return.
void MinimumAndRecovery() {
    World world(2);
    world.budget = 4000 * kMiB;
    world.other = 4000 * kMiB;
    world.texturesWant = world.texturesHeld = 400 * kMiB;
    world.Fill(100, 40.0);
    for (int i = 0; i < 60 * 60; ++i) world.Frame();
    CHECK(world.texturesHeld / kMiB >= 79 && world.texturesHeld / kMiB <= 80);
    // It fell as long as there was anything idle.
    CHECK(world.shares.IdleMs() < 10000 && world.Idle(5.5) == 0);
    world.other = 1000 * kMiB;
    double last = world.now;
    std::uint64_t idleMs = world.shares.IdleMs();
    for (int i = 0; i < 60 * 90; ++i) {
        world.Frame();
        if (world.shares.IdleMs() == idleMs) continue;
        CHECK(world.shares.IdleMs() > idleMs && world.now - last > 9.7);
        idleMs = world.shares.IdleMs();
        last = world.now;
    }
    CHECK(idleMs == 60000);
    CHECK(world.texturesHeld == world.texturesWant);
}

void Registrations() {
    memory::BudgetTarget target;
    memory::MemoryShares shares(target);
    CHECK(!shares.Allowance());
    shares.Update(100, 0, 1.0);
    CHECK(!shares.Allowance());
    auto textures = shares.Register({ .name = "textures", .flexible = true });
    textures.reset();
    textures = shares.Register({ .name = "again", .flexible = true });
    textures->Report({ .held = 10 * kMiB });
    // One that went no longer counts.
    auto cache = shares.Register({ .name = "cache" });
    cache->Report({ .held = 50 * kMiB, .idle = 50 * kMiB });
    shares.Update(100 * kMiB, 1000 * kMiB, 2.0);
    CHECK(shares.Last().clients.idle == 50 * kMiB);
    CHECK(shares.Last().others == 40 * kMiB);
    cache.reset();
    shares.Update(100 * kMiB, 1000 * kMiB, 3.0);
    CHECK(shares.Last().clients.idle == 0);
    CHECK(shares.Report(3.0).has_value() && !shares.Report(4.0).has_value());
}

// When memory counts as short, and how fast the age follows. The target is 92 %, the aim 90 %.
void Shortness() {
    constexpr std::uint64_t kMiB = 10ull << 20;  // a budget of 10,000 MiB: on a small one the reserve is the lower limit
    const auto update = [](memory::MemoryShares& shares, std::uint64_t mib, double seconds) { shares.Update(mib * kMiB, 1000 * kMiB, seconds); return shares.Short(); };
    memory::BudgetTarget target;
    target.SetPercent(memory::BudgetTarget::kHighestPercent);
    {
        memory::MemoryShares shares(target);
        auto cache = shares.Register({ .name = "cache" });
        auto textures = shares.Register({ .name = "textures", .flexible = true });
        cache->Report({ .held = 500 * kMiB, .leaving = 200 * kMiB, .idle = 100 * kMiB });
        // What is on its way out is not asked for again.
        CHECK(!update(shares, 1000, 1.0) && shares.IdleMs() == 60000);
        cache->Report({ .held = 300 * kMiB, .idle = 100 * kMiB });
        CHECK(!update(shares, 900, 2.0));
        // What the textures miss is asked of the caches.
        textures->Report({ .held = 10 * kMiB, .missing = 50 * kMiB });
        CHECK(update(shares, 900, 3.0) && shares.IdleMs() == 30000);
        // One step in half a second, however often it looks.
        CHECK(update(shares, 900, 3.25) && shares.IdleMs() == 30000);
        CHECK(update(shares, 900, 3.5) && shares.IdleMs() == 15000);
    }
    memory::MemoryShares shares(target);
    // Short above the target, until below the aim.
    CHECK(!update(shares, 910, 1.0) && update(shares, 930, 2.0) && update(shares, 910, 3.0) && !update(shares, 890, 4.0) && !update(shares, 910, 5.0));
}

}  // namespace

int main() {
    Registrations();
    Shortness();
    Plenty();
    Order();
    AskedOnce(1024.0);
    AskedOnce(60.0);
    for (std::uint32_t seed = 1; seed <= 8; ++seed) Steady(seed);
    MinimumAndRecovery();
    if (failures == 0) std::printf("MemoryShares: all passed\n");
    return failures == 0 ? 0 : 1;
}
