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
    CHECK(target.Highest(budget) == 875 * kMiB);  // the budget without the reserve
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

void Reserve() {
    memory::BudgetTarget target;
    // An eighth of a small budget, and no more than kMostReserve.
    CHECK(target.Reserve(1000 * kMiB) == 125 * kMiB);
    CHECK(target.Reserve(3072 * kMiB) == 384 * kMiB);
    CHECK(target.Reserve(15000 * kMiB) == memory::BudgetTarget::kMostReserve);
    CHECK(target.Reserve(0) == 0 && target.Highest(0) == 0);
    // On a big card the shares leave more than the reserve, so it changes nothing.
    CHECK(target.Highest(10000 * kMiB) == 9200 * kMiB);
    CHECK(target.Limit(10000 * kMiB) == 8000 * kMiB);
    // A target over the highest share takes the highest.
    target.SetPercent(92.0f);
    CHECK(target.Limit(1000 * kMiB) == 875 * kMiB);
    CHECK(target.Aim(1000 * kMiB) == 855 * kMiB);
    // The reserve is a share of a test's budget.
    target.SetTestBudget(800);
    CHECK(target.Reserve(1000 * kMiB) == 100 * kMiB);
}

void Wanted() {
    memory::BudgetTarget target;
    const std::uint64_t budget = 10000 * kMiB;
    // Refused below the target, as when another program holds the rest: the target goes under the use.
    target.Want(100 * kMiB, 6000 * kMiB);
    CHECK(target.Wanted() == 100 * kMiB);
    CHECK(target.Limit(budget) == 5900 * kMiB);
    CHECK(target.Aim(budget) == 5700 * kMiB);
    CHECK(target.Highest(budget) == 5900 * kMiB);
    CHECK(target.Follow(6000 * kMiB, budget));
    // Two waiters add up, and the last to go ends it.
    target.Want(50 * kMiB, 5950 * kMiB);
    CHECK(target.Limit(budget) == 5800 * kMiB);
    target.Want(-100 * static_cast<std::int64_t>(kMiB), 0);
    CHECK(target.Limit(budget) == 5900 * kMiB);
    target.Want(-50 * static_cast<std::int64_t>(kMiB), 0);
    CHECK(target.Wanted() == 0);
    CHECK(target.Limit(budget) == 8000 * kMiB);
    CHECK(!target.Follow(6000 * kMiB, budget));
    // It never raises the target, more than all there is leaves nothing, and an unknown use changes nothing.
    target.Want(10 * kMiB, 9900 * kMiB);
    CHECK(target.Limit(budget) == 8000 * kMiB);
    target.Want(9000 * kMiB, 50 * kMiB);
    CHECK(target.Limit(budget) == 0 && target.Aim(budget) == 0);
    memory::BudgetTarget unknown;
    unknown.Want(10 * kMiB, 0);
    CHECK(unknown.Limit(budget) == 8000 * kMiB);
}

void Follow() {
    memory::BudgetTarget target;
    const std::uint64_t budget = 1000 * kMiB;
    CHECK(target.DriverBudget() == 0);
    CHECK(!target.Follow(800 * kMiB, budget));  // at the limit is not over
    CHECK(!target.Over());
    CHECK(target.DriverBudget() == budget);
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
    Reserve();
    Wanted();
    Follow();
    Counters();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("BudgetTarget tests passed\n");
    return 0;
}
