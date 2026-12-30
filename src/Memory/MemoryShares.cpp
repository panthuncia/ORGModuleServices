#include <ORGModuleServices/Memory/MemoryShares.h>

#include <algorithm>
#include <format>
#include <utility>

namespace org::services::memory {

namespace {

std::uint64_t Less(std::uint64_t a_from, std::uint64_t a_what) { return a_from > a_what ? a_from - a_what : 0; }

}  // namespace

void MemoryShares::Client::Report(const MemoryFigures& a_figures) {
    std::lock_guard lock(m_mutex);
    m_figures = a_figures;
}

MemoryFigures MemoryShares::Client::Figures() const {
    std::lock_guard lock(m_mutex);
    return m_figures;
}

MemoryShares::MemoryShares(const BudgetTarget& a_target, const Desc& a_desc) : m_target(a_target), m_desc(a_desc), m_idleMs(a_desc.mostIdleMs) {}

std::shared_ptr<MemoryShares::Client> MemoryShares::Register(ClientDesc a_desc) {
    std::lock_guard lock(m_mutex);
    std::erase_if(m_clients, [](const auto& client) { return client.expired(); });
    auto client = std::make_shared<Client>(std::move(a_desc));
    m_clients.push_back(client);
    return client;
}

void MemoryShares::Update(std::uint64_t a_usage, std::uint64_t a_driverBudget, double a_seconds) {
    if (a_driverBudget == 0 || a_seconds - m_lookedAt < m_desc.lookSeconds) return;
    m_lookedAt = a_seconds;

    MemoryFigures sum;
    std::uint64_t flexible = 0;
    float minimumShare = 0.0f;
    std::string text;
    std::lock_guard lock(m_mutex);
    for (const auto& each : m_clients) {
        const auto client = each.lock();
        if (!client) continue;
        const MemoryFigures figures = client->Figures();
        sum.leaving += figures.leaving;
        sum.missing += figures.missing;
        if (client->Desc().flexible) {
            flexible += figures.held;
            minimumShare = std::max(minimumShare, client->Desc().minimumShare);
        } else {
            sum.held += figures.held;
            sum.idle += figures.idle;
            sum.busy |= figures.busy;
        }
        text += std::format("; {} {} MiB ({} leaving, {} idle, {} missing)", client->Desc().name, figures.held >> 20, figures.leaving >> 20, figures.idle >> 20, figures.missing >> 20);
    }

    const std::uint64_t budget = m_target.Budget(a_driverBudget), limit = m_target.Limit(a_driverBudget), aim = m_target.Aim(a_driverBudget);
    const std::uint64_t leaving = sum.leaving + m_target.PendingFrees();
    const std::uint64_t load = Less(a_usage, leaving) + sum.missing;
    const bool isShort = load > (m_short.load(std::memory_order_relaxed) ? aim : limit);
    m_short.store(isShort, std::memory_order_relaxed);
    if (isShort) m_shortAt = a_seconds;

    std::uint64_t idleMs = m_idleMs.load(std::memory_order_relaxed);
    const double since = a_seconds - m_changedAt;
    if (isShort) {
        // One step, then see what came of it: what a cache lets go shows as leaving, and as less use after that.
        if (idleMs > m_desc.leastIdleMs && sum.idle != 0 && since >= m_desc.stepSeconds && (!sum.busy || since >= m_desc.patienceSeconds)) {
            idleMs = std::max(idleMs / 2, m_desc.leastIdleMs);
            m_changedAt = a_seconds;
        }
    } else if (idleMs < m_desc.mostIdleMs && a_seconds - std::max(m_changedAt, m_shortAt) >= m_desc.calmSeconds && load + sum.idle <= aim) {
        // What stays twice as long is about twice as much.
        idleMs = std::min(idleMs * 2, m_desc.mostIdleMs);
        m_changedAt = a_seconds;
    }
    m_idleMs.store(idleMs, std::memory_order_relaxed);

    // A rise counts within a second, a fall takes tens: what was just replaced stays allocated until its last frame retires, and a load's spike passes.
    // Idle memory is left out before the smoothing, so that its going changes nothing here.
    const std::uint64_t others = Less(a_usage, flexible + sum.idle + leaving);
    if (!m_measured) m_figures.others = others;
    else if (others > m_figures.others) m_figures.others += (others - m_figures.others) / 4;
    else m_figures.others -= (m_figures.others - others) / 20;
    m_measured = true;

    m_figures.budget = budget;
    m_figures.usage = a_usage;
    m_figures.allowance = std::max(Less(limit, m_figures.others), static_cast<std::uint64_t>(static_cast<double>(budget) * minimumShare));
    m_figures.clients = sum;
    m_figures.idleMs = idleMs;
    m_figures.isShort = isShort;
    m_clientText = std::move(text);
}

std::optional<std::uint64_t> MemoryShares::Allowance() const {
    std::lock_guard lock(m_mutex);
    return m_measured ? std::optional(m_figures.allowance) : std::nullopt;
}

MemoryShares::Figures MemoryShares::Last() const {
    std::lock_guard lock(m_mutex);
    return m_figures;
}

std::optional<std::string> MemoryShares::Report(double a_seconds) {
    std::lock_guard lock(m_mutex);
    if (!m_measured) return {};
    const bool news = m_figures.idleMs != m_reportedIdleMs || m_figures.isShort != m_reportedShort;
    if (!news && a_seconds - m_reportedAt < 60.0) return {};
    m_reportedAt = a_seconds;
    m_reportedIdleMs = m_figures.idleMs;
    m_reportedShort = m_figures.isShort;
    return std::format("{}, idle contents stay {:.1f} s; use {} of {} MiB, others {}, allowance {}{}", m_figures.isShort ? "short" : "enough", static_cast<double>(m_figures.idleMs) / 1000.0,
        m_figures.usage >> 20, m_figures.budget >> 20, m_figures.others >> 20, m_figures.allowance >> 20, m_clientText);
}

}  // namespace org::services::memory
