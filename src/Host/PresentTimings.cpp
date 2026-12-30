#include <ORGModuleServices/Host/PresentTimings.h>

#include <algorithm>
#include <iterator>
#include <utility>

namespace org::services::host {

bool Frame::Timed() const {
    return std::ranges::any_of(epochs, [](const Epoch& epoch) { return !epoch.ranges.empty(); });
}

void PresentTimings::OnEpochSubmitted(std::uint64_t hostFrame, std::uint32_t id, std::uint64_t ownerFrame) {
    m_submitted.push_back({.hostFrame = hostFrame, .id = id, .ownerFrame = ownerFrame});
}

void PresentTimings::OnCompletedFrame(std::uint64_t hostFrame, const org::runtime::IStatisticsService& stats) {
    const auto& timestamps = stats.GetCompletedTimestamps();
    std::vector<Range> ranges;
    ranges.reserve(timestamps.size());
    for (const auto& timestamp : timestamps)
        ranges.push_back({.name = std::string(timestamp.name),
            .queue = timestamp.queueKind,
            .kind = timestamp.kind,
            .replayed = timestamp.replayed,
            .occurrence = timestamp.occurrence,
            .beginTick = timestamp.beginTick,
            .endTick = timestamp.endTick,
            .ms = timestamp.milliseconds});
    OnCompletedFrame(hostFrame, std::move(ranges), stats.GetGpuTicksToMilliseconds());
}

void PresentTimings::OnCompletedFrame(std::uint64_t hostFrame, std::vector<Range> ranges, double msPerTick) {
    m_completions.Push({hostFrame, msPerTick, std::move(ranges)});
}

void PresentTimings::AddExternalRange(Range range) {
    Completion completion;
    completion.ranges.push_back(std::move(range));
    m_completions.Push(std::move(completion));
}

void PresentTimings::Take(Completion&& completion) {
    const auto append = [&](std::vector<Range>& to) {
        to.insert(to.end(), std::make_move_iterator(completion.ranges.begin()), std::make_move_iterator(completion.ranges.end()));
    };
    if (completion.hostFrame == kExternal) {
        if (!m_pending.empty())
            append(m_pending.back().external);
        else if (m_external.size() < m_desc.heldExternalRanges)
            append(m_external);
        return;
    }
    for (auto& frame : m_pending) {
        const auto epoch = std::ranges::find(frame.epochs, completion.hostFrame, &Epoch::hostFrame);
        if (epoch == frame.epochs.end())
            continue;
        epoch->completed = true;
        frame.msPerTick = completion.msPerTick;
        append(epoch->ranges);
        return;
    }
    // Its Present was handed on already.
}

std::vector<Frame> PresentTimings::OnPresent() {
    if (!m_submitted.empty())
        m_pending.push_back({.present = m_presents, .epochs = std::exchange(m_submitted, {}), .external = std::exchange(m_external, {})});
    ++m_presents;
    m_completions.Drain([this](Completion&& completion) { Take(std::move(completion)); });
    std::vector<Frame> done;
    while (!m_pending.empty()) {
        auto& frame = m_pending.front();
        frame.complete = std::ranges::all_of(frame.epochs, &Epoch::completed);
        if (!frame.complete && frame.present + m_desc.patiencePresents >= m_presents)
            break;
        done.push_back(std::move(frame));
        m_pending.pop_front();
    }
    return done;
}

QueueTimes TimesOf(std::span<const Epoch> epochs, Queue queue, std::initializer_list<RangeKind> kinds, double msPerTick) {
    QueueTimes times;
    for (const auto& epoch : epochs)
        for (const auto& range : epoch.ranges)
            if (range.queue == queue && range.Timed() && std::ranges::find(kinds, range.kind) != kinds.end())
                times.items.push_back({&range, &epoch});
    if (times.items.empty())
        return times;
    std::ranges::sort(times.items, {}, [](const QueueTimes::Item& item) { return item.range->beginTick; });
    const std::uint64_t begin = times.items.front().range->beginTick;
    std::uint64_t end = begin;
    for (auto& item : times.items) {
        const auto& range = *item.range;
        const std::uint64_t from = (std::max)(end, range.beginTick);
        if (range.endTick > from)
            item.selfMs = range.ms * (static_cast<double>(range.endTick - from) / static_cast<double>(range.endTick - range.beginTick));
        times.busyMs += item.selfMs;
        end = (std::max)(end, range.endTick);
    }
    times.spanMs = static_cast<double>(end - begin) * msPerTick;
    return times;
}

}  // namespace org::services::host
