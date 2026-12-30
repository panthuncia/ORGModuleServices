#include <ORGModuleServices/PublishedWords.h>

#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/CommitUploads.h>

#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <utility>

namespace org::services {

PublishedWords::PublishedWords(std::shared_ptr<BackingPool> pool, std::shared_ptr<Buffer> standIn, std::string name)
    : m_pool(std::move(pool)), m_versions(VersionedBuffer::CreateLateBound(std::move(standIn))), m_name(std::move(name)) {}

PublishedWords::Publication PublishedWords::Publish(CommitUploads& uploads, std::span<const std::uint32_t> words) {
    BackingPool::AcquireInfo acquired;
    auto lease = std::make_shared<BackingLease>(m_pool->Acquire(
        {.capacityClass = std::bit_ceil(std::max<std::uint64_t>(64, words.size())), .stride = 4, .name = m_name}, BackingPool::kAnyEpoch, &acquired));
    if (!*lease)
        throw std::runtime_error("allocation failed: " + acquired.error);
    const std::uint32_t srv = (*lease)->srvIndex;
    if (!srv)
        throw std::runtime_error("missing GPU descriptor");
    // Copied first, because the lease moves into the version.
    auto buffer = (*lease)->buffer;
    uploads(buffer, words.data(), words.size_bytes(), 0);
    return {m_versions->PublishLate(std::move(buffer), std::move(lease)), srv};
}

} // namespace org::services
