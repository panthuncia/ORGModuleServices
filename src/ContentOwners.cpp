#include <ORGModuleServices/ContentOwners.h>

#include <algorithm>
#include <iterator>
#include <utility>

namespace org::services {

void ContentOwners::Set(const void* target, std::uint64_t offset, std::uint64_t bytes, std::span<const std::shared_ptr<const void>> owners) {
    if (!bytes || (m_ranges.empty() && owners.empty()))
        return;
    const std::uint64_t end = offset + bytes;
    // Same range and same owners, as for a row rewritten every frame with the same bindings.
    if (const auto same = m_ranges.find({target, offset});
        same != m_ranges.end() && same->second.bytes == bytes && std::ranges::equal(same->second.group->owners, owners))
        return;
    // Visit every overlapping range, starting with the one that begins before offset.
    auto it = m_ranges.lower_bound({target, offset});
    if (it != m_ranges.begin()) {
        const auto before = std::prev(it);
        if (before->first.first == target && before->first.second + before->second.bytes > offset)
            it = before;
    }
    while (it != m_ranges.end() && it->first.first == target && it->first.second < end) {
        const std::uint64_t first = it->first.second, last = first + it->second.bytes;
        if (last > end)
            m_ranges.insert_or_assign({target, end}, Range{last - end, it->second.group});
        if (first < offset) {
            it->second.bytes = offset - first;
            ++it;
            continue; // the bytes after the write, if any, are past its end
        }
        // Counted by the ranges that share it: only they hold a group.
        if (it->second.group.use_count() == 1) {
            for (auto& owner : it->second.group->owners)
                m_replaced.push_back(std::move(owner));
            m_changed = true;
        }
        it = m_ranges.erase(it);
    }
    if (!owners.empty()) {
        m_ranges.insert_or_assign({target, offset}, Range{bytes, std::make_shared<Group>(Group{{owners.begin(), owners.end()}})});
        m_changed = true;
    }
}

ContentOwners::Lists ContentOwners::TakeLists() {
    Lists lists;
    // An owner replaced in one range and named by another is active only.
    std::ranges::sort(m_replaced);
    const auto duplicates = std::ranges::unique(m_replaced);
    m_replaced.erase(duplicates.begin(), duplicates.end());
    std::vector<std::uint8_t> named(m_replaced.size());
    ++m_walks;
    for (const auto& [key, range] : m_ranges) {
        if (std::exchange(range.group->visited, m_walks) == m_walks)
            continue;
        for (const auto& owner : range.group->owners) {
            lists.active.push_back(owner);
            if (const auto found = std::ranges::lower_bound(m_replaced, owner); found != m_replaced.end() && *found == owner)
                named[static_cast<std::size_t>(found - m_replaced.begin())] = 1;
        }
    }
    for (std::size_t i = 0; i < m_replaced.size(); ++i)
        if (!named[i])
            lists.retiring.push_back(std::move(m_replaced[i]));
    m_replaced.clear();
    return lists;
}

std::shared_ptr<const void> ContentOwners::Snapshot(const SealLists& seal) {
    if (!m_changed)
        return m_sealed;
    auto lists = TakeLists();
    // The next snapshot leaves the retiring owners out. Kept as the last one, this would hold them for as long as nothing changes.
    m_changed = !lists.retiring.empty();
    m_sealed = seal ? seal(std::move(lists)) : nullptr;
    ++m_snapshotsMade;
    return m_sealed;
}

std::shared_ptr<const void> ContentOwners::Snapshot(const Seal& seal) {
    return Snapshot(SealLists([&](Lists lists) -> std::shared_ptr<const void> {
        if (!seal)
            return nullptr;
        lists.active.insert(lists.active.end(), std::make_move_iterator(lists.retiring.begin()), std::make_move_iterator(lists.retiring.end()));
        return seal(std::move(lists.active));
    }));
}

ContentOwners::Counts ContentOwners::TakeCounts() {
    Counts counts{.ranges = m_ranges.size(), .snapshotsMade = std::exchange(m_snapshotsMade, 0)};
    ++m_walks;
    for (const auto& [key, range] : m_ranges)
        if (std::exchange(range.group->visited, m_walks) != m_walks)
            counts.owners += range.group->owners.size();
    return counts;
}

} // namespace org::services
