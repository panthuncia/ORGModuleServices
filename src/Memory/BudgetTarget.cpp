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
    return Share(a_driverBudget, Percent());
}

std::uint64_t BudgetTarget::Aim(std::uint64_t a_driverBudget) const {
    return Share(a_driverBudget, std::max(Percent() - kMarginPercent, 0.0f));
}

std::uint64_t BudgetTarget::Highest(std::uint64_t a_driverBudget) const {
    return Share(a_driverBudget, kHighestPercent);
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
    return over;
}

bool BudgetTarget::Over() const {
    return m_over.load(std::memory_order_relaxed);
}

}  // namespace org::services::memory
