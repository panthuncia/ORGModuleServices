#include <ORGModuleServices/Host/BuildRequests.h>

#include <ORGModuleServices/BuildContext.h>
#include <ORGModuleServices/StagedBuilds.h>

#include <format>
#include <utility>

namespace org::services::host {

BuildRequests::BuildRequests(Desc desc) : m_desc(std::move(desc)) {}

void BuildRequests::Issue(Wanted wanted, std::string_view why) {
    auto* builds = m_desc.builds ? m_desc.builds() : nullptr;
    if (!builds) {
        // Nothing is built while the graph is inactive, so a change applies at once.
        if (wanted.change)
            wanted.change();
        return;
    }
    std::string reason(why);
    if (wanted.structural) {
        const auto count = m_structuralBuilds.fetch_add(1, std::memory_order_relaxed) + 1;
        const bool every = wanted.all || static_cast<bool>(wanted.change);
        m_desc.hooks.Log(LogLevel::Info,
                         std::format("structural rebuild {} ({}): {}", count,
                                     every ? std::string("every epoch") : std::format("{} epochs, {} ids", wanted.epochs.size(), wanted.ids.size()), why));
        reason = std::format("structural: {}", why);
    }
    // A change rebuilds every epoch on its own.
    if (wanted.change) {
        builds->Change(std::move(wanted.change), reason);
        return;
    }
    if (wanted.all) {
        builds->RequestAll(reason);
        return;
    }
    for (const auto epoch : wanted.epochs)
        builds->Request(epoch, reason);
    for (const auto& id : wanted.ids)
        builds->RequestFor(id, reason);
}

void BuildRequests::Ask(Wanted wanted, std::string_view why, const std::source_location& where) {
    // A structural request means an identity no version covers changed. The host counts it once, here: a change it makes
    // covers the requests made inside it.
    std::shared_ptr<void> late;
    if (wanted.structural && m_desc.lateChange)
        late = m_desc.lateChange(why, where);
    {
        const std::lock_guard lock(m_mutex);
        if (m_framesBegun && !m_desc.inAdoptionPoint()) {
            m_kept.push_back({std::move(wanted), std::string(why)});
            return;
        }
    }
    Issue(std::move(wanted), why);
}

void BuildRequests::IssueAdoptionRequests() {
    std::vector<Asked> kept;
    {
        const std::lock_guard lock(m_mutex);
        m_framesBegun = true;
        kept = std::exchange(m_kept, {});
    }
    for (auto& asked : kept)
        Issue(std::move(asked.wanted), asked.why);
}

std::shared_ptr<const void> BuildRequests::Input() const {
    if (const auto* build = org::services::CurrentBuild())
        return build->input;
    // The host's own builds on the owner thread (an epoch's first build, setup) read the owner's state now.
    auto* builds = m_desc.builds ? m_desc.builds() : nullptr;
    return builds ? builds->OwnerInput() : nullptr;
}

}  // namespace org::services::host
