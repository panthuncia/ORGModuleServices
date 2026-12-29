#include <ORGModuleServices/Memory/SlabDrain.h>

#include <algorithm>
#include <stdexcept>

namespace org::services::memory {

SlabDrain::SlabDrain(const Desc& a_desc) : m_desc(a_desc), m_slabs(a_desc.slabs), m_groups(a_desc.groups) {
    m_changes.missing.resize(a_desc.groups);
}

void SlabDrain::Open(std::uint32_t a_slab, std::uint32_t a_group, std::uint64_t a_capacity) {
    if (a_group >= m_groups.size() || m_slabs.at(a_slab).state != State::Absent) throw std::logic_error("SlabDrain: the slab is here already, or its group does not exist");
    m_slabs[a_slab] = { .capacity = a_capacity, .group = a_group, .state = State::Open };
}

void SlabDrain::SetLive(std::uint32_t a_slab, std::uint64_t a_live) {
    if (m_slabs[a_slab].state != State::Absent) m_slabs[a_slab].live = a_live;
}

void SlabDrain::Vacate(std::uint32_t a_slab, std::uint64_t a_tick) {
    Slab& slab = m_slabs.at(a_slab);
    if (slab.state != State::Open) throw std::logic_error("SlabDrain: only an open slab can be vacated");
    slab.state = State::Closing;
    slab.closedAt = a_tick;
    slab.emptySince = 0;
    slab.vacated = true;
}

void SlabDrain::Close(std::uint32_t a_slab, std::uint64_t a_tick) {
    Slab& slab = m_slabs[a_slab];
    slab.state = State::Closing;
    slab.closedAt = a_tick;
    slab.emptySince = 0;
    m_changes.closed.push_back(a_slab);
}

const SlabDrain::Changes& SlabDrain::Plan(std::span<const Need> a_needs, std::uint64_t a_tick, std::uint64_t a_countedAt, bool a_memoryShort) {
    if (a_needs.size() != m_groups.size()) throw std::invalid_argument("SlabDrain: one need per group");
    m_changes.closed.clear();
    m_changes.reopened.clear();
    m_changes.empty.clear();
    std::ranges::fill(m_changes.missing, 0u);
    for (Group& group : m_groups) {
        group.figures = {};
        group.any = false;
    }

    for (std::uint32_t index = 0; index < m_slabs.size(); ++index) {
        Slab& slab = m_slabs[index];
        if (slab.state == State::Absent) continue;
        Group& group = m_groups[slab.group];
        if (slab.state == State::Open) {
            group.figures.capacity += slab.capacity;
            group.figures.live += slab.live;
            ++group.figures.open;
            // Of equals the last, so what stays gathers at the front.
            if (!group.any || slab.live <= m_slabs[group.least].live) group.least = index;
            group.any = true;
            continue;
        }
        // A count from before the owner stopped handing out says nothing about what came after.
        if (slab.live != 0 || a_countedAt <= slab.closedAt) slab.emptySince = 0;
        else if (slab.emptySince == 0) slab.emptySince = a_tick + 1;
        if (slab.emptySince != 0 && a_tick + 1 - slab.emptySince >= m_desc.quietTicks) {
            slab = {};
            m_changes.empty.push_back(index);
            continue;
        }
        if (slab.vacated) continue;
        group.figures.closingLive += slab.live;
        ++group.figures.closing;
    }

    for (std::uint32_t g = 0; g < m_groups.size(); ++g) {
        Group& group = m_groups[g];
        GroupFigures& figures = group.figures;
        const Need& need = a_needs[g];
        // What closing slabs still hold needs a place in the open ones.
        const auto free = [&]() -> std::uint64_t {
            const std::uint64_t used = figures.live + figures.closingLive;
            return figures.capacity > used ? figures.capacity - used : 0;
        };
        const auto overdrawn = [&]() -> std::uint64_t {
            const std::uint64_t used = figures.live + figures.closingLive;
            return used > figures.capacity ? used - figures.capacity : 0;
        };

        // Too little room: closing slabs come back first, those with the most live before others, then new ones are asked for.
        while (free() + need.coming < need.room + overdrawn() && m_desc.reopens && figures.closing != 0) {
            std::uint32_t most = 0;
            bool found = false;
            for (std::uint32_t index = 0; index < m_slabs.size(); ++index) {
                const Slab& slab = m_slabs[index];
                if (slab.state != State::Closing || slab.vacated || slab.group != g || (found && slab.live <= m_slabs[most].live)) continue;
                most = index;
                found = true;
            }
            Slab& slab = m_slabs[most];
            slab.state = State::Open;
            figures.capacity += slab.capacity;
            figures.live += slab.live;
            figures.closingLive -= slab.live;
            ++figures.open;
            --figures.closing;
            m_changes.reopened.push_back(most);
        }
        const std::uint64_t wanted = need.room + overdrawn();
        if (free() + need.coming < wanted) {
            m_changes.missing[g] = wanted - free() - need.coming;
            group.surplusSince = 0;
            continue;
        }

        // Room to spare: the group could lose the slab with the least live, and still have its room once that has moved.
        const auto spare = [&](std::uint32_t index) { return free() >= need.room + m_slabs[index].capacity; };
        if (!group.any || need.coming != 0 || !spare(group.least)) {
            group.surplusSince = 0;
            continue;
        }
        if (group.surplusSince == 0) group.surplusSince = a_tick + 1;
        if (a_tick + 1 - group.surplusSince < m_desc.settleTicks) continue;
        const auto close = [&](std::uint32_t index) {
            const Slab& slab = m_slabs[index];
            figures.capacity -= slab.capacity;
            figures.live -= slab.live;
            figures.closingLive += slab.live;
            --figures.open;
            ++figures.closing;
            Close(index, a_tick);
        };
        // Those with nothing in them cost nothing. Of the others one at a time, so the owner's work for it stays small.
        if (m_slabs[group.least].live == 0) {
            for (std::uint32_t index = static_cast<std::uint32_t>(m_slabs.size()); index-- != 0;) {
                const Slab& slab = m_slabs[index];
                if (slab.state == State::Open && slab.group == g && slab.live == 0 && spare(index)) close(index);
            }
        } else if (figures.closingLive == 0) {
            const Slab& slab = m_slabs[group.least];
            if (a_memoryShort || static_cast<double>(slab.live) <= static_cast<double>(slab.capacity) * m_desc.drainBelow) close(group.least);
        }
    }
    return m_changes;
}

}  // namespace org::services::memory
