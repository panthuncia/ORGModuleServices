// BudgetTarget: the shares of the budget, the test budget, and the hysteresis between Limit and Aim. CPU only.

#include <ORGModuleServices/Memory/BudgetTarget.h>

#include <cstdint>
#include <cstdio>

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

void Shares() {
    memory::BudgetTarget target;
    CHECK(target.Percent() == memory::BudgetTarget::kDefaultPercent);
    const std::uint64_t budget = 1000 * kMiB;
    CHECK(target.Budget(budget) == budget);
    CHECK(target.Limit(budget) == 800 * kMiB);
    CHECK(target.Aim(budget) == 780 * kMiB);
    CHECK(target.Highest(budget) == 920 * kMiB);
    // The target is clamped to [0, kHighestPercent].
    target.SetPercent(100.0f);
    CHECK(target.Percent() == memory::BudgetTarget::kHighestPercent);
    target.SetPercent(-5.0f);
    CHECK(target.Percent() == 0.0f);
    CHECK(target.Aim(budget) == 0);
    CHECK(target.Limit(0) == 0);
}

void TestBudget() {
    memory::BudgetTarget target(500);
    CHECK(target.Budget(1000 * kMiB) == 500 * kMiB);
    CHECK(target.Limit(1000 * kMiB) == 400 * kMiB);
    // It only lowers the driver's.
    CHECK(target.Budget(300 * kMiB) == 300 * kMiB);
    target.SetTestBudget(0);
    CHECK(target.Budget(1000 * kMiB) == 1000 * kMiB);
    target.SetTestBudget(200);
    CHECK(target.Budget(1000 * kMiB) == 200 * kMiB);
}

void Follow() {
    memory::BudgetTarget target;
    const std::uint64_t budget = 1000 * kMiB;
    CHECK(!target.Follow(800 * kMiB, budget));  // at the limit is not over
    CHECK(!target.Over());
    CHECK(target.Follow(801 * kMiB, budget));
    CHECK(target.Over());
    // Once over, use stays over until it is down to Aim.
    CHECK(target.Follow(790 * kMiB, budget));
    CHECK(target.Follow(781 * kMiB, budget));
    CHECK(!target.Follow(780 * kMiB, budget));
    CHECK(!target.Follow(790 * kMiB, budget));
    // Without a budget nothing is over.
    CHECK(!target.Follow(5000 * kMiB, 0));
}

void Counters() {
    memory::BudgetTarget target;
    CHECK(target.Releasing() == 0 && target.PendingFrees() == 0);
    target.SetReleasing(7);
    target.SetPendingFrees(9);
    CHECK(target.Releasing() == 7);
    CHECK(target.PendingFrees() == 9);
}

}  // namespace

int main() {
    Shares();
    TestBudget();
    Follow();
    Counters();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("BudgetTarget tests passed\n");
    return 0;
}
