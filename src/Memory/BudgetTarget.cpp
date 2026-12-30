#include <ORGModuleServices/Memory/BudgetTarget.h>

#include <algorithm>

namespace org::services::memory {

std::uint64_t BudgetTarget::Share(std::uint64_t a_driverBudget, float a_percent) const {
    return static_cast<std::uint64_t>(static_cast<double>(Budget(a_driverBudget)) * a_percent / 100.0);
}

void BudgetTarget::SetPercent(float a_percent) {
    m_percent.store(std::clamp(a_percent, 0.0f, kHighestPercent), std::memory_order_relaxed);
}

float BudgetTarget::Percent() const {
    return m_percent.load(std::memory_order_relaxed);
}

std::uint64_t BudgetTarget::Budget(std::uint64_t a_driverBudget) const {
    const auto test = m_testBudget.load(std::memory_order_relaxed);
    return test ? std::min(test, a_driverBudget) : a_driverBudget;
}

std::uint64_t BudgetTarget::Limit(std::uint64_t a_driverBudget) const {
    return std::min(Share(a_driverBudget, Percent()), Highest(a_driverBudget));
}

std::uint64_t BudgetTarget::Aim(std::uint64_t a_driverBudget) const {
    const auto limit = Limit(a_driverBudget);
    return limit - std::min(limit, Share(a_driverBudget, kMarginPercent));
}

std::uint64_t BudgetTarget::Highest(std::uint64_t a_driverBudget) const {
    return WithWanted(std::min(Share(a_driverBudget, kHighestPercent), Budget(a_driverBudget) - Reserve(a_driverBudget)));
}

std::uint64_t BudgetTarget::Reserve(std::uint64_t a_driverBudget) const {
    return std::min(Budget(a_driverBudget) / kReserveShare, kMostReserve);
}

std::uint64_t BudgetTarget::WithWanted(std::uint64_t a_limit) const {
    const auto wanted = Wanted();
    const auto refusedAt = m_refusedAt.load(std::memory_order_relaxed);
    return wanted && refusedAt ? std::min(a_limit, refusedAt - std::min(refusedAt, wanted)) : a_limit;
}

void BudgetTarget::Want(std::int64_t a_bytes, std::uint64_t a_usage) {
    if (a_bytes > 0) {
        m_refusedAt.store(a_usage, std::memory_order_relaxed);
    }
    m_wanted.fetch_add(a_bytes, std::memory_order_relaxed);
}

std::uint64_t BudgetTarget::Wanted() const {
    return static_cast<std::uint64_t>(std::max<std::int64_t>(m_wanted.load(std::memory_order_relaxed), 0));
}

void BudgetTarget::SetTestBudget(std::uint64_t a_mib) {
    m_testBudget.store(a_mib << 20, std::memory_order_relaxed);
}

void BudgetTarget::SetReleasing(std::uint64_t a_bytes) {
    m_releasing.store(a_bytes, std::memory_order_relaxed);
}

std::uint64_t BudgetTarget::Releasing() const {
    return m_releasing.load(std::memory_order_relaxed);
}

void BudgetTarget::SetPendingFrees(std::uint64_t a_bytes) {
    m_pendingFrees.store(a_bytes, std::memory_order_relaxed);
}

std::uint64_t BudgetTarget::PendingFrees() const {
    return m_pendingFrees.load(std::memory_order_relaxed);
}

bool BudgetTarget::Follow(std::uint64_t a_usage, std::uint64_t a_driverBudget) {
    const bool over = a_driverBudget && a_usage > (Over() ? Aim(a_driverBudget) : Limit(a_driverBudget));
    m_over.store(over, std::memory_order_relaxed);
    m_driverBudget.store(a_driverBudget, std::memory_order_relaxed);
    return over;
}

bool BudgetTarget::Over() const {
    return m_over.load(std::memory_order_relaxed);
}

std::uint64_t BudgetTarget::DriverBudget() const {
    return m_driverBudget.load(std::memory_order_relaxed);
}

}  // namespace org::services::memory
