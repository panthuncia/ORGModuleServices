#include <ORGModuleServices/Memory/SlabPool.h>

#include <algorithm>
#include <format>
#include <stdexcept>

namespace org::services::memory {

namespace {

SlabDrain::Desc DrainDesc(const SlabPool::Desc& a_desc) {
    return { .slabs = static_cast<std::uint32_t>(a_desc.buffer.limitBytes / std::max(a_desc.buffer.slabBytes, 1u)),
        .groups = static_cast<std::uint32_t>(a_desc.groups.size()), .settleTicks = a_desc.settleTicks, .quietTicks = a_desc.quietTicks,
        .drainBelow = a_desc.drainBelow, .reopens = a_desc.reopens };
}

}  // namespace

SlabPool::SlabPool(const Desc& a_desc)
    : m_groups(a_desc.groups), m_retryTicks(a_desc.retryTicks), m_buffer(a_desc.buffer), m_drain(DrainDesc(a_desc)), m_slabs(m_buffer.SlabCount()),
      m_coming(a_desc.groups.size()), m_needs(a_desc.groups.size()) {}

SlabPool::SlabPool(const Desc& a_desc, std::shared_ptr<org::SlabMemory> a_memory)
    : m_groups(a_desc.groups), m_retryTicks(a_desc.retryTicks), m_buffer(a_desc.buffer, std::move(a_memory)), m_drain(DrainDesc(a_desc)),
      m_slabs(m_buffer.SlabCount()), m_coming(a_desc.groups.size()), m_needs(a_desc.groups.size()) {}

void SlabPool::Keep(std::uint32_t a_slabs) {
    if (a_slabs == 0) return;
    const auto run = m_buffer.Acquire(a_slabs);
    if (!run || run->first != 0) throw std::logic_error("SlabPool: the kept slabs come first, and must fit the limit");
    m_kept = a_slabs;
}

void SlabPool::Vacate(std::uint32_t a_slab, std::uint64_t a_tick) {
    m_drain.Vacate(a_slab, a_tick);
    m_slabs[a_slab].state = State::Closing;
    ++m_closing;
}

bool SlabPool::Update(std::span<const std::uint64_t> a_room, std::uint64_t a_tick, std::uint64_t a_countedAt, bool a_memoryShort) {
    if (a_room.size() != m_groups.size()) throw std::invalid_argument("SlabPool: one room per group");
    bool changed = false;
    const auto set = [&](std::uint32_t slab, State state) {
        m_slabs[slab].state = state;
        changed = true;
    };
    for (const org::SlabRun run : m_buffer.TakeReady()) {
        if (run.first < m_kept) {
            for (std::uint32_t slab = 0; slab < run.count; ++slab) set(slab, State::Kept);
            continue;
        }
        const std::uint32_t group = m_slabs[run.first].group;
        m_coming[group] -= m_groups[group].capacity;
        m_drain.Open(run.first, group, m_groups[group].capacity);
        set(run.first, State::Open);
    }
    for (const org::SlabRun run : m_buffer.TakeFailed()) {
        m_retryAt = a_tick + m_retryTicks;
        if (run.first < m_kept) {
            // The owner's own slabs are worth asking for until they come. They got the lowest place before, and nothing took it since.
            (void)m_buffer.Acquire(run.count);
            continue;
        }
        m_coming[m_slabs[run.first].group] -= m_groups[m_slabs[run.first].group].capacity;
    }

    for (std::size_t group = 0; group < m_groups.size(); ++group) m_needs[group] = { .room = a_room[group], .coming = m_coming[group] };
    const auto& changes = m_drain.Plan(m_needs, a_tick, a_countedAt, a_memoryShort);
    for (const std::uint32_t slab : changes.closed) {
        set(slab, State::Closing);
        ++m_closing;
    }
    for (const std::uint32_t slab : changes.reopened) {
        set(slab, State::Open);
        --m_closing;
    }
    for (const std::uint32_t slab : changes.empty) {
        set(slab, State::None);
        --m_closing;
        m_buffer.Release({ slab, m_groups[m_slabs[slab].group].slabsPerRun });
    }
    m_full = m_waiting = a_tick < m_retryAt;
    // A group whose runs find no place does not keep shorter ones from theirs.
    for (std::size_t group = 0; group < m_groups.size() && !m_waiting; ++group) {
        const std::uint64_t capacity = m_groups[group].capacity;
        for (std::uint64_t missing = changes.missing[group]; missing != 0 && capacity != 0; missing -= std::min(missing, capacity)) {
            const auto run = m_buffer.Acquire(m_groups[group].slabsPerRun, m_groups[group].place);
            if (!run) {
                m_full = true;
                break;
            }
            m_slabs[run->first].group = static_cast<std::uint32_t>(group);
            m_coming[group] += capacity;
        }
    }
    return changed;
}

std::optional<std::string> SlabPool::Report(std::uint64_t a_usedBytes, std::uint64_t a_idleBytes, double a_seconds) {
    const org::SlabFigures figures = m_buffer.Figures();
    const std::uint64_t changes = figures.mappedSlabs + figures.releasedSlabs + figures.failedSlabs;
    const double since = a_seconds - m_reportedAt;
    if (since < 2.0 || (changes == m_reportedChanges && since < 60.0)) return {};
    m_reportedChanges = changes;
    m_reportedAt = a_seconds;
    const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1048576.0; };
    return std::format("limit {:.0f} MiB, mapped {:.0f} (coming {:.0f}, going {:.0f}), in use {:.0f}, idle {:.0f}, slabs of {:.0f}: {} closing, "
                       "{} mapped {} released {} failed so far, heap {:.2f} ms and mapping {:.2f} ms a slab, longest wait {:.1f} ms{}",
        mib(figures.limitBytes), mib(figures.mappedBytes), mib(figures.mappingBytes), mib(figures.retiringBytes), mib(a_usedBytes), mib(a_idleBytes),
        mib(m_buffer.SlabBytes()), m_closing, figures.mappedSlabs, figures.releasedSlabs, figures.failedSlabs,
        figures.mappedSlabs ? figures.heapMs / static_cast<double>(figures.mappedSlabs) : 0.0,
        figures.mappedSlabs ? figures.mapMs / static_cast<double>(figures.mappedSlabs) : 0.0, figures.longestWaitMs,
        figures.onDemand ? "" : ", all of it allocated: no reserved buffers here");
}

}  // namespace org::services::memory
