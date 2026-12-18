#include <ORGModuleServices/Host/PresentTimings.h>

#include <Render/Runtime/IStatisticsService.h>

#include <algorithm>
#include <utility>

namespace org::services::host {

PresentTimings::PresentTimings() : PresentTimings(Desc{}) {}

PresentTimings::PresentTimings(Desc desc) : m_desc(desc), m_epochs((std::max<std::size_t>)(1, desc.epochRing)) {}

void PresentTimings::OnEpochSubmitted(std::uint64_t hostFrame, const char* stage, std::int64_t submitTime) {
    std::lock_guard lock(m_mutex);
    m_epochs[hostFrame % m_epochs.size()] = {hostFrame, m_present, submitTime, stage};
    auto& pending = m_pending[m_present];
    pending.frame.present = m_present;
    pending.frame.window = m_window;
    ++pending.frame.epochs;
    for (auto& range : m_external)
        pending.frame.ranges.push_back(std::move(range));
    m_external.clear();
}

void PresentTimings::AddExternalRange(Range range) {
    std::lock_guard lock(m_mutex);
    if (!m_pending.empty()) {
        m_pending.rbegin()->second.frame.ranges.push_back(std::move(range));
        return;
    }
    // Bounded, in case no epoch is submitted for a while.
    if (m_external.size() < m_desc.heldExternalRanges)
        m_external.push_back(std::move(range));
}

void PresentTimings::OnCompletedFrame(std::uint64_t hostFrame, const org::runtime::IStatisticsService& stats) {
    std::vector<Range> ranges;
    const auto& timestamps = stats.GetCompletedTimestamps();
    ranges.reserve(timestamps.size());
    for (const auto& timestamp : timestamps) {
        Range range;
        range.name = std::string(timestamp.name);
        range.queue = timestamp.queueKind == rhi::QueueKind::Graphics  ? Queue::Graphics
                      : timestamp.queueKind == rhi::QueueKind::Compute ? Queue::Compute
                                                                       : Queue::Copy;
        range.kind = timestamp.kind == org::runtime::TimestampRangeKind::Barrier ? RangeKind::Barrier
                     : timestamp.kind == org::runtime::TimestampRangeKind::Sub   ? RangeKind::Sub
                                                                                 : RangeKind::Pass;
        range.beginTick = timestamp.beginTick;
        range.endTick = timestamp.endTick;
        range.ms = timestamp.milliseconds;
        ranges.push_back(std::move(range));
    }
    std::lock_guard lock(m_mutex);
    auto& slot = m_epochs[hostFrame % m_epochs.size()];
    // Not one of the host's epochs, or its Present was given up.
    if (slot.hostFrame != hostFrame)
        return;
    slot.hostFrame = ~0ull;
    const auto pending = m_pending.find(slot.present);
    if (pending == m_pending.end())
        return;
    auto& frame = pending->second.frame;
    frame.graphicsMsPerTick = stats.GetGpuTicksToMilliseconds();
    for (auto& range : ranges) {
        range.submitQpc = slot.time;
        range.stage = slot.stage;
        frame.ranges.push_back(std::move(range));
    }
    ++pending->second.completed;
}

std::uint64_t PresentTimings::OnPresent(std::vector<Frame>& completed) {
    completed.clear();
    std::uint64_t dropped = 0;
    std::lock_guard lock(m_mutex);
    ++m_present;
    for (auto it = m_pending.begin(); it != m_pending.end() && it->first < m_present;) {
        if (it->second.completed >= it->second.frame.epochs) {
            completed.push_back(std::move(it->second.frame));
        } else if (it->first + m_desc.patiencePresents < m_present) {
            ++dropped;
        } else {
            break;
        }
        it = m_pending.erase(it);
    }
    m_dropped += dropped;
    return dropped;
}

void PresentTimings::SetWindow(std::uint32_t window) {
    std::lock_guard lock(m_mutex);
    m_window = window;
}

std::uint64_t PresentTimings::Dropped() {
    std::lock_guard lock(m_mutex);
    return m_dropped;
}

}  // namespace org::services::host
