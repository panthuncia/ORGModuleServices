#include <ORGModuleServices/Memory/SlabRanges.h>

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace org::services::memory {

namespace {
SlabPool::Desc OneGroup(SlabPool::Desc a_desc, std::uint32_t a_unitBytes) {
    if (a_unitBytes == 0 || a_desc.buffer.slabBytes % a_unitBytes != 0) throw std::invalid_argument("SlabRanges: a slab holds whole units");
    a_desc.groups = { { 1, a_desc.buffer.slabBytes / a_unitBytes } };
    // Only empty slabs can go, and those are out of the free ranges as they close: nothing is left to come back to.
    a_desc.drainBelow = 0.0f;
    a_desc.reopens = false;
    return a_desc;
}
}  // namespace

SlabRanges::SlabRanges(SlabPool::Desc a_desc, std::uint32_t a_unitBytes)
    : m_unitBytes(a_unitBytes)
    , m_unitsPerSlab(a_unitBytes ? a_desc.buffer.slabBytes / a_unitBytes : 0)
    , m_pool(OneGroup(std::move(a_desc), a_unitBytes))
    , m_live(m_pool.SlabCount())
    , m_open(m_pool.SlabCount()) {}

SlabRanges::SlabRanges(SlabPool::Desc a_desc, std::uint32_t a_unitBytes, std::shared_ptr<org::SlabMemory> a_memory)
    : m_unitBytes(a_unitBytes)
    , m_unitsPerSlab(a_unitBytes ? a_desc.buffer.slabBytes / a_unitBytes : 0)
    , m_pool(OneGroup(std::move(a_desc), a_unitBytes), std::move(a_memory))
    , m_live(m_pool.SlabCount())
    , m_open(m_pool.SlabCount()) {}

std::optional<std::uint32_t> SlabRanges::Allocate(std::uint32_t a_units) {
    for (auto it = m_free.begin(); it != m_free.end(); ++it) {
        if (it->second < a_units) continue;
        const std::uint32_t first = it->first;
        const std::uint32_t left = it->second - a_units;
        m_free.erase(it);
        if (left != 0) m_free[first + a_units] = left;
        m_used += a_units;
        Count(first, a_units, true);
        return first;
    }
    m_missing = std::max(m_missing, a_units);
    return {};
}

void SlabRanges::Free(std::uint32_t a_first, std::uint32_t a_units) {
    if (a_units == 0) return;
    m_used -= a_units;
    Count(a_first, a_units, false);
    AddFree(a_first, a_units);
}

bool SlabRanges::Update(std::uint64_t a_tick) {
    // A range found no place although the free ones may add up to it: then a whole slab more than those.
    const std::uint64_t capacity = m_pool.Figures(0).capacity;
    const std::uint64_t free = capacity > m_used ? capacity - m_used : 0;
    const std::uint64_t ahead = m_used != 0 ? m_unitsPerSlab / 4 : 0;
    const std::uint64_t room = m_missing != 0 ? std::max(free + 1, ahead) : ahead;
    m_missing = 0;
    // The CPU's own counts are never old. Never short of memory: the pool would then close a slab that holds ranges, which can't move.
    m_pool.Update({ &room, 1 }, a_tick, a_tick, false);
    bool arrived = false;
    for (std::uint32_t slab = 0; slab < m_pool.SlabCount(); ++slab) {
        const bool open = m_pool.StateOf(slab) == SlabPool::State::Open;
        if (open == m_open[slab]) continue;
        m_open[slab] = open;
        const std::uint32_t first = slab * m_unitsPerSlab;
        if (open) {
            AddFree(first, m_unitsPerSlab);
            arrived = true;
            continue;
        }
        // It closed, so it was empty: all of it is within one free range.
        const auto range = std::prev(m_free.upper_bound(first));
        const std::uint32_t before = first - range->first;
        const std::uint32_t after = range->second - before - m_unitsPerSlab;
        if (before != 0) range->second = before;
        else m_free.erase(range);
        if (after != 0) m_free[first + m_unitsPerSlab] = after;
    }
    return arrived;
}

void SlabRanges::AddFree(std::uint32_t a_first, std::uint32_t a_units) {
    auto next = m_free.lower_bound(a_first);
    if (next != m_free.begin()) {
        const auto previous = std::prev(next);
        if (previous->first + previous->second == a_first) {
            a_first = previous->first;
            a_units += previous->second;
            m_free.erase(previous);
        }
    }
    if (next != m_free.end() && a_first + a_units == next->first) {
        a_units += next->second;
        m_free.erase(next);
    }
    m_free[a_first] = a_units;
}

void SlabRanges::Count(std::uint32_t a_first, std::uint32_t a_units, bool a_taken) {
    while (a_units != 0) {
        const std::uint32_t slab = a_first / m_unitsPerSlab;
        const std::uint32_t here = std::min(a_units, (slab + 1) * m_unitsPerSlab - a_first);
        m_live[slab] = a_taken ? m_live[slab] + here : m_live[slab] - here;
        m_pool.SetLive(slab, m_live[slab]);
        a_first += here;
        a_units -= here;
    }
}

}  // namespace org::services::memory
