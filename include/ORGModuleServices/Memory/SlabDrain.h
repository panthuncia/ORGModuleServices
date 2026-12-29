#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace org::services::memory {

/**
 * @brief Decides which slabs of a cache get memory, which are emptied, and when an emptied one may be released.
 *
 * It pairs with a buffer whose memory comes in slabs (OpenRenderGraph's SlabBuffer) but knows no GPU objects. The owner says how
 * much of each slab is live, a number per slab that the owner or the GPU counts. This class never sees the entries, so its
 * cost follows the slabs, not what is in them.
 *
 * A slab belongs to a group: one of the size classes a cache has, or the only group. Slabs of a group share their free room. A slab's life here:
 *
 *   Open (memory is there) -> open -> closing -> empty (the owner releases it)
 *
 * The owner hands out nothing in a closing slab, and moves what is live there or lets it go. If the group needs room again first, a
 * closing slab opens again.
 *
 * Several slabs that hold one thing larger than a slab count as one: the first stands for all of them, with the capacity of all.
 *
 * Capacity, live and room are in the owner's unit: bytes, pages or blocks. Ticks are the owner's frames. One thread at a time calls it.
 */
class SlabDrain {
public:
    struct Desc {
        std::uint32_t slabs = 0;
        std::uint32_t groups = 1;
        /** @brief A group must have had a slab too many for this long before one is closed, so that a pause gives nothing back. */
        std::uint32_t settleTicks = 120;
        /** @brief How long a closed slab must have been empty before it is released: the frames that may still read what was in it. */
        std::uint32_t quietTicks = 4;
        /** @brief A slab with a larger live share is not emptied, except when memory is short: moving its contents costs more than it gives. */
        float drainBelow = 0.25f;
        /** @brief Whether a closing slab may open again. Not when what was freed there could be handed out while a frame still reads it. */
        bool reopens = true;
    };

    struct Need {
        /** @brief Free room the group should have. It covers what may be asked for until a new slab arrives. */
        std::uint64_t room = 0;
        /** @brief Capacity already asked for that has not arrived. */
        std::uint64_t coming = 0;
    };

    struct Changes {
        std::vector<std::uint32_t> closed;    // hand out nothing there any more
        std::vector<std::uint32_t> reopened;  // hand out again
        std::vector<std::uint32_t> empty;     // release the memory; the slab is unknown here from now on
        std::vector<std::uint64_t> missing;   // per group: capacity to ask for
    };

    struct GroupFigures {
        std::uint64_t capacity = 0;     // of open slabs
        std::uint64_t live = 0;         // in open slabs
        std::uint64_t closingLive = 0;  // in closing slabs, still to be moved
        std::uint32_t open = 0;
        std::uint32_t closing = 0;      // without the vacated ones
    };

    explicit SlabDrain(const Desc& a_desc);

    /** @brief A slab's memory arrived. It is open and has nothing live. */
    void Open(std::uint32_t a_slab, std::uint32_t a_group, std::uint64_t a_capacity);
    /** @brief The owner's count for a slab, as of the tick given to the next Plan. Ignored for a slab that is not here. */
    void SetLive(std::uint32_t a_slab, std::uint64_t a_live);
    /**
     * @brief The owner's own choice: an open slab closes now, for another group to have its memory. Its contents go, so they need no
     * place in the group's other slabs, and it does not open again. It goes once it is empty, like any other.
     */
    void Vacate(std::uint32_t a_slab, std::uint64_t a_tick);

    /**
     * @brief Once per tick: what to do now. a_countedAt is the tick the live counts were taken at. A count from before a slab was
     * closed does not show it empty. The result is valid until the next call.
     */
    const Changes& Plan(std::span<const Need> a_needs, std::uint64_t a_tick, std::uint64_t a_countedAt, bool a_memoryShort);

    /** @brief A group's figures at the last Plan. */
    const GroupFigures& Figures(std::uint32_t a_group) const { return m_groups[a_group].figures; }
    bool IsOpen(std::uint32_t a_slab) const { return m_slabs[a_slab].state == State::Open; }
    bool IsClosing(std::uint32_t a_slab) const { return m_slabs[a_slab].state == State::Closing; }

private:
    enum class State : std::uint8_t { Absent, Open, Closing };
    struct Slab {
        std::uint64_t capacity = 0;
        std::uint64_t live = 0;
        std::uint64_t closedAt = 0;
        std::uint64_t emptySince = 0;  // tick + 1; 0: not seen empty since it was closed
        std::uint32_t group = 0;
        State state = State::Absent;
        bool vacated = false;
    };
    struct Group {
        GroupFigures figures;
        std::uint64_t surplusSince = 0;  // tick + 1; 0: no slab too many
        std::uint32_t least = 0;         // the open slab with the least live, the last of equals
        bool any = false;
    };

    void Close(std::uint32_t a_slab, std::uint64_t a_tick);

    Desc m_desc;
    std::vector<Slab> m_slabs;
    std::vector<Group> m_groups;
    Changes m_changes;
};

}  // namespace org::services::memory
