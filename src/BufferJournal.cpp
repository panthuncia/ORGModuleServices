#include <ORGModuleServices/BufferJournal.h>

#include <ORGModuleServices/BackingPool.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>

namespace org::services {

BufferJournal::BufferJournal(std::uint32_t elementStride) : m_elementStride(elementStride) {}

void BufferJournal::Initialize(std::span<const std::byte> bytes, std::uint64_t elementCount, std::uint64_t capacity) {
    if (m_elementStride == 0 || elementCount > capacity || bytes.size() != elementCount * m_elementStride)
        throw std::invalid_argument("invalid buffer journal initial image");
    std::lock_guard lock(m_mutex);
    m_previous.reset();
    m_writes.clear();
    m_journalBaseSequence = 0;
    m_byteSize = bytes.size();
    m_pages.clear();
    m_pages.reserve((bytes.size() + BufferImage::PageBytes - 1u) / BufferImage::PageBytes);
    for (std::size_t offset = 0; offset < bytes.size(); offset += BufferImage::PageBytes) {
        const auto size = (std::min)(BufferImage::PageBytes, bytes.size() - offset);
        m_pages.push_back(std::make_shared<BufferImage::Page>(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
            bytes.begin() + static_cast<std::ptrdiff_t>(offset + size)));
    }
    m_elementCount = elementCount;
    m_capacity = capacity;
    m_writeSequence = 1;
}

std::uint64_t BufferJournal::AppendWrite(std::uint64_t elementOffset, std::span<const std::byte> bytes, std::uint64_t resultingElementCount) {
    if (m_elementStride == 0 || bytes.empty() || bytes.size() % m_elementStride != 0)
        throw std::invalid_argument("buffer journal write is not row aligned");
    const auto writeElements = bytes.size() / m_elementStride;
    if (elementOffset > (std::numeric_limits<std::uint64_t>::max)() - writeElements || elementOffset + writeElements > resultingElementCount)
        throw std::out_of_range("buffer journal write exceeds logical extent");
    std::lock_guard lock(m_mutex);
    if (resultingElementCount > m_capacity) throw std::out_of_range("buffer journal write exceeds desired capacity");
    const auto sequence = ++m_writeSequence;
    const auto logicalElementCount = (std::max)(m_elementCount, resultingElementCount);
    const auto desiredSize = static_cast<std::size_t>(logicalElementCount * m_elementStride);
    const auto byteOffset = static_cast<std::size_t>(elementOffset * m_elementStride);
    // The rows this write adds beside its own read as zero. A backing filled before a smaller image replaced a larger one holds
    // something else there, so they are journaled too.
    if (desiredSize > m_byteSize) {
        const auto writeEnd = byteOffset + bytes.size();
        if (byteOffset > m_byteSize) m_writes.push_back(BufferWrite{sequence, m_byteSize, byteOffset - m_byteSize});
        if (const auto tail = (std::max)(writeEnd, m_byteSize); desiredSize > tail) m_writes.push_back(BufferWrite{sequence, tail, desiredSize - tail});
    }
    ResizePages(desiredSize);
    std::size_t sourceOffset = 0;
    while (sourceOffset < bytes.size()) {
        const auto absoluteOffset = byteOffset + sourceOffset;
        const auto pageIndex = absoluteOffset / BufferImage::PageBytes;
        const auto pageOffset = absoluteOffset % BufferImage::PageBytes;
        // A page a capture still shares is cloned before the write (captures are immutable).
        if (m_pages[pageIndex].use_count() != 1) m_pages[pageIndex] = std::make_shared<BufferImage::Page>(*m_pages[pageIndex]);
        const auto copySize = (std::min)(bytes.size() - sourceOffset, m_pages[pageIndex]->size() - pageOffset);
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(sourceOffset), copySize,
            m_pages[pageIndex]->begin() + static_cast<std::ptrdiff_t>(pageOffset));
        sourceOffset += copySize;
    }
    m_byteSize = desiredSize;
    m_writes.push_back(BufferWrite{sequence, byteOffset, static_cast<std::uint64_t>(bytes.size())});
    m_elementCount = logicalElementCount;
    DropOldWrites();
    return m_writeSequence;
}

void BufferJournal::ResizePages(std::size_t byteSize) {
    const auto required = (byteSize + BufferImage::PageBytes - 1u) / BufferImage::PageBytes;
    if (m_pages.size() > required) m_pages.resize(required);
    // Growth can begin in a later page, so the former tail page grows to its newly covered extent too (vector::resize zero-fills).
    for (std::size_t pageIndex = 0; pageIndex < required; ++pageIndex) {
        const auto pageSize = (std::min)(BufferImage::PageBytes, byteSize - pageIndex * BufferImage::PageBytes);
        if (pageIndex == m_pages.size()) {
            m_pages.push_back(std::make_shared<BufferImage::Page>(pageSize));
            continue;
        }
        auto& page = m_pages[pageIndex];
        if (page->size() == pageSize) continue;
        // A page a capture still shares is cloned before it changes (captures are immutable).
        if (page.use_count() != 1) page = std::make_shared<BufferImage::Page>(*page);
        page->resize(pageSize);
    }
}

std::uint64_t BufferJournal::Commit(std::span<const ByteWrite> writes, std::uint64_t elementCount, std::uint64_t capacity, bool skipUnchanged) {
    if (m_elementStride == 0 || elementCount > (std::numeric_limits<std::size_t>::max)() / m_elementStride)
        throw std::invalid_argument("invalid buffer journal extent");
    const auto byteSize = static_cast<std::size_t>(elementCount * m_elementStride);
    for (const auto& write : writes)
        if (write.byteOffset > byteSize || write.bytes.size() > byteSize - write.byteOffset)
            throw std::out_of_range("buffer journal write exceeds logical extent");
    std::lock_guard lock(m_mutex);
    const auto sequence = m_writeSequence + 1u;
    const auto journaled = m_writes.size();
    capacity = (std::max)({capacity, elementCount, m_capacity, std::uint64_t{1}});
    const bool resized = byteSize != m_byteSize || capacity != m_capacity;
    if (byteSize > m_byteSize) m_writes.push_back(BufferWrite{sequence, m_byteSize, byteSize - m_byteSize});
    ResizePages(byteSize);
    m_byteSize = byteSize;
    m_elementCount = elementCount;
    m_capacity = capacity;
    // Compared and journaled in blocks of this size; changed blocks that touch are one write.
    constexpr std::size_t kBlock = 256u;
    static_assert(BufferImage::PageBytes % kBlock == 0u);
    for (const auto& write : writes) {
        const auto begin = static_cast<std::size_t>(write.byteOffset), end = begin + write.bytes.size();
        std::size_t open = end;  // where the current run of changed blocks starts (end: none)
        for (std::size_t offset = begin; offset < end;) {
            const auto next = (std::min)(end, (offset / kBlock + 1u) * kBlock);
            auto& page = m_pages[offset / BufferImage::PageBytes];
            const auto pageOffset = offset % BufferImage::PageBytes;
            const auto* source = write.bytes.data() + (offset - begin);
            if (std::memcmp(page->data() + pageOffset, source, next - offset) != 0) {
                if (page.use_count() != 1) page = std::make_shared<BufferImage::Page>(*page);
                std::memcpy(page->data() + pageOffset, source, next - offset);
                if (open == end) open = offset;
            } else if (open != end) {
                m_writes.push_back(BufferWrite{sequence, open, offset - open});
                open = end;
            }
            offset = next;
        }
        if (open != end) m_writes.push_back(BufferWrite{sequence, open, end - open});
    }
    // The first commit is a version even when it is empty: sequence 0 names none.
    if (skipUnchanged && !resized && m_writes.size() == journaled && m_writeSequence != 0u) return m_writeSequence;
    m_writeSequence = sequence;
    // A zero-length checkpoint closes a sequence that changed no byte.
    if (m_writes.size() == journaled) m_writes.push_back(BufferWrite{sequence, byteSize, 0u});
    DropOldWrites();
    return m_writeSequence;
}

void BufferJournal::SetHistoryLimit(std::size_t writes) {
    std::lock_guard lock(m_mutex);
    m_historyLimit = writes;
    DropOldWrites();
}

void BufferJournal::DropOldWrites() {
    // Dropped at twice the limit, so that a write costs a constant share of it.
    if (m_historyLimit == 0u || m_writes.size() < 2u * m_historyLimit) return;
    // Whole sequences go: a backing at the base has every write of it.
    const auto base = m_writes[m_writes.size() - m_historyLimit].sequence - 1u;
    m_journalBaseSequence = (std::max)(m_journalBaseSequence, base);
    std::erase_if(m_writes, [&](const BufferWrite& write) { return write.sequence <= m_journalBaseSequence; });
}

std::uint64_t BufferJournal::ReplaceImage(std::span<const std::byte> bytes, std::uint64_t elementCount, std::uint64_t capacity) {
    if (m_elementStride == 0 || elementCount > capacity || bytes.size() != elementCount * m_elementStride)
        throw std::invalid_argument("invalid buffer journal replacement image");
    std::lock_guard lock(m_mutex);
    m_capacity = (std::max)(m_capacity, capacity);
    m_elementCount = elementCount;
    ++m_writeSequence;
    m_byteSize = bytes.size();
    m_pages.clear();
    m_pages.reserve((bytes.size() + BufferImage::PageBytes - 1u) / BufferImage::PageBytes);
    for (std::size_t offset = 0; offset < bytes.size(); offset += BufferImage::PageBytes) {
        const auto size = (std::min)(BufferImage::PageBytes, bytes.size() - offset);
        m_pages.push_back(std::make_shared<BufferImage::Page>(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
            bytes.begin() + static_cast<std::ptrdiff_t>(offset + size)));
    }
    m_writes.push_back(BufferWrite{m_writeSequence, 0u, static_cast<std::uint64_t>(bytes.size())});
    DropOldWrites();
    return m_writeSequence;
}

void BufferJournal::RequestCapacity(std::uint64_t capacity) {
    std::lock_guard lock(m_mutex);
    if (capacity <= m_capacity) return;
    m_capacity = capacity;
    ++m_writeSequence;
    // A capacity-only revision needs a zero-length checkpoint to close the captured sequence without inventing a data write.
    m_writes.push_back(BufferWrite{m_writeSequence, m_elementCount * m_elementStride, 0u});
    DropOldWrites();
}

BufferJournal::Capture BufferJournal::CaptureDesired() const {
    std::lock_guard lock(m_mutex);
    Capture capture;
    capture.writeSequence = m_writeSequence;
    capture.elementCount = m_elementCount;
    capture.capacity = m_capacity;
    capture.previous = m_previous;
    capture.writes = m_writes;
    std::vector<std::shared_ptr<const BufferImage::Page>> pages(m_pages.begin(), m_pages.end());
    capture.image = BufferImage::FromPages(std::move(pages), m_byteSize);
    capture.journalBaseSequence = m_journalBaseSequence;
    return capture;
}

void BufferJournal::SetBackingPool(const std::shared_ptr<const BackingPool>& pool) {
    std::lock_guard lock(m_mutex);
    m_backingPool = pool;
}

void BufferJournal::Acknowledge(const std::shared_ptr<const PublishedBufferVersion>& version) {
    if (!version) return;
    std::shared_ptr<const BackingPool> pool;
    {
        std::lock_guard lock(m_mutex);
        pool = m_backingPool.lock();
    }
    // The floor is read outside the journal's mutex (the pool serializes it on its own). It only decides how far back the journal
    // reaches: a backing below the base the next capture names is written whole, so a floor that moved meanwhile costs uploads,
    // never correctness.
    const auto floor = pool ? pool->OldestContentEpoch() : std::nullopt;
    std::lock_guard lock(m_mutex);
    if (version->writeSequence > m_writeSequence || (m_previous && version->writeSequence <= m_previous->writeSequence)) return;
    m_previous = version;
    const auto base = floor ? (std::min)(version->writeSequence, *floor) : version->writeSequence;
    // Never back past writes already dropped.
    m_journalBaseSequence = (std::max)(m_journalBaseSequence, base);
    std::erase_if(m_writes, [&](const BufferWrite& write) { return write.sequence <= m_journalBaseSequence; });
}

std::uint64_t BufferJournal::DesiredSequence() const {
    std::lock_guard lock(m_mutex);
    return m_writeSequence;
}

bool BufferJournal::HasUnpublishedChanges() const {
    std::lock_guard lock(m_mutex);
    return !m_previous || m_previous->writeSequence != m_writeSequence;
}

} // namespace org::services
