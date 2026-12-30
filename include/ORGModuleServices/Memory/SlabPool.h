#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <ORGModuleServices/Memory/SlabDrain.h>

#include "Resources/Buffers/SlabBuffer.h"

namespace org::services::memory {

/**
 * @brief A cache's video memory in slabs: a SlabBuffer that a SlabDrain runs.
 *
 * Once per frame the owner says how much room each group should have and how much of each slab is live. The pool asks for slabs,
 * closes and releases them. The owner reads each slab's state and hands it on to whoever hands out places, usually the GPU. The
 * rules are SlabDrain's, the life of the memory is SlabBuffer's.
 *
 * Larger things than a slab: a group's slabs come in runs of slabsPerRun. The run's first slab stands for all of them.
 *
 * One thread at a time calls it. Its cost follows the slabs, never what is in them.
 */
class SlabPool {
public:
    struct Group {
        std::uint32_t slabsPerRun = 1;
        /** @brief What a run holds, in the owner's unit. */
        std::uint64_t capacity = 0;
        /** @brief Where its runs go. */
        org::SlabPlace place = {};
    };
    struct Desc {
        org::SlabBufferDesc buffer;
        std::vector<Group> groups;
        std::uint32_t settleTicks = 120;
        std::uint32_t quietTicks = 4;
        float drainBelow = 0.25f;
        bool reopens = true;
        /** @brief How long to ask for nothing after a slab got no memory. */
        std::uint32_t retryTicks = 120;
    };
    /** @brief None: no memory, or on its way in or out. Kept: memory the owner took for itself. */
    enum class State : std::uint8_t { None, Open, Closing, Kept };

    explicit SlabPool(const Desc& a_desc);
    /** @brief With a made buffer, for tests. */
    SlabPool(const Desc& a_desc, std::shared_ptr<org::SlabMemory> a_memory);

    /** @brief Before the first Update: the first slabs are the owner's for good and never drain. They are Kept once they have memory. */
    void Keep(std::uint32_t a_slabs);
    /** @brief A slab's live amount, for the next Update. Of a run, the first slab's. */
    void SetLive(std::uint32_t a_slab, std::uint64_t a_live) { m_drain.SetLive(a_slab, a_live); }
    /** @brief An open slab closes now, to give its memory to another group: see SlabDrain::Vacate. The owner lets go of what is in it. */
    void Vacate(std::uint32_t a_slab, std::uint64_t a_tick);
    /**
     * @brief Once per tick. a_room: per group, the free room it should have. a_countedAt: the tick the live amounts are from.
     * @return Whether a slab's state changed.
     */
    bool Update(std::span<const std::uint64_t> a_room, std::uint64_t a_tick, std::uint64_t a_countedAt, bool a_memoryShort);

    std::uint32_t SlabCount() const { return m_buffer.SlabCount(); }
    std::uint32_t SlabBytes() const { return m_buffer.SlabBytes(); }
    State StateOf(std::uint32_t a_slab) const { return m_slabs[a_slab].state; }
    std::uint32_t GroupOf(std::uint32_t a_slab) const { return m_slabs[a_slab].group; }
    /** @brief The limit is reached, or the device had no memory: room that is missing does not come. */
    bool Full() const { return m_full; }
    /** @brief A run that the group asks for now would get a place, and the last failure is long enough ago. */
    bool CanGet(std::uint32_t a_group) const { return !m_waiting && m_buffer.Fits(m_groups[a_group].slabsPerRun, m_groups[a_group].place); }
    bool Draining() const { return m_closing != 0; }
    /** @brief Capacity a group has asked for that is not here yet. */
    std::uint64_t Coming(std::uint32_t a_group) const { return m_coming[a_group]; }
    const SlabDrain::GroupFigures& Figures(std::uint32_t a_group) const { return m_drain.Figures(a_group); }
    const org::SlabBuffer& Buffer() const { return m_buffer; }

    /**
     * @brief The log line, when slabs came or went since the last one (every two seconds at most) and once a minute.
     */
    std::optional<std::string> Report(std::uint64_t a_usedBytes, std::uint64_t a_idleBytes, double a_seconds);

private:
    struct Slab {
        State state = State::None;
        std::uint32_t group = 0;
    };
    std::vector<Group> m_groups;
    std::uint32_t m_retryTicks = 0;
    org::SlabBuffer m_buffer;
    SlabDrain m_drain;
    std::vector<Slab> m_slabs;
    std::vector<std::uint64_t> m_coming;  // per group, asked for and not here
    std::vector<SlabDrain::Need> m_needs;
    std::uint32_t m_kept = 0;
    std::uint32_t m_closing = 0;
    std::uint64_t m_retryAt = 0;
    bool m_full = false;
    bool m_waiting = false;  // after a slab got no memory
    std::uint64_t m_reportedChanges = 0;
    double m_reportedAt = -1.0e9;
};

}  // namespace org::services::memory
