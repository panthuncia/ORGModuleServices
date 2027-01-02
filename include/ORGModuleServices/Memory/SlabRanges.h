#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <ORGModuleServices/Memory/SlabPool.h>

namespace org::services::memory {

/**
 * @brief Ranges of any size in a buffer whose memory comes and goes in slabs, for data that the CPU places and frees.
 *
 * Ranges are in units of the owner's. Allocate takes the lowest place with memory. When there is none it has more slabs asked for, and
 * the owner tries again in a later frame. A quarter of a slab is kept free ahead of demand. A slab that holds nothing goes back when
 * the others have that. Nothing is ever moved, so slabs only go when their owner frees what is in them, also when memory is short.
 *
 * One thread at a time calls it. Update's cost follows the slabs, the others' the free ranges.
 */
class SlabRanges {
public:
    /** @brief a_desc's groups are ignored: there is one, of single slabs. A slab must hold a whole number of units. */
    SlabRanges(SlabPool::Desc a_desc, std::uint32_t a_unitBytes);
    /** @brief With a made buffer, for tests. */
    SlabRanges(SlabPool::Desc a_desc, std::uint32_t a_unitBytes, std::shared_ptr<org::SlabMemory> a_memory);

    /** @brief The first unit of a range, or none for now. More than MostUnits never fit. */
    std::optional<std::uint32_t> Allocate(std::uint32_t a_units);
    /** @brief The owner calls it once no frame reads the range any more. */
    void Free(std::uint32_t a_first, std::uint32_t a_units);
    /** @brief Once per frame. @return Whether memory arrived. */
    bool Update(std::uint64_t a_tick);

    /** @brief The longest range that is sure to find a place: a slab. */
    std::uint32_t MostUnits() const { return m_unitsPerSlab; }
    std::uint32_t UsedUnits() const { return m_used; }
    /** @brief No more slabs come: the limit is reached, or the device had no memory. */
    bool Full() const { return m_pool.Full(); }
    const org::SlabBuffer& Buffer() const { return m_pool.Buffer(); }
    std::optional<std::string> Report(double a_seconds) { return m_pool.Report(std::uint64_t{ m_used } * m_unitBytes, 0, a_seconds); }

private:
    void AddFree(std::uint32_t a_first, std::uint32_t a_units);
    void Count(std::uint32_t a_first, std::uint32_t a_units, bool a_taken);

    std::uint32_t m_unitBytes;
    std::uint32_t m_unitsPerSlab;
    SlabPool m_pool;
    std::map<std::uint32_t, std::uint32_t> m_free;  // first -> count, joined
    std::vector<std::uint32_t> m_live;              // per slab
    std::vector<bool> m_open;                       // per slab: its units are in m_free or taken
    std::uint32_t m_used = 0;
    std::uint32_t m_missing = 0;  // units of the largest range that found no place since the last Update
};

}  // namespace org::services::memory
