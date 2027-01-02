#pragma once

// Words published whole each time they change, such as an encoding that a frame's passes read. Every version is immutable: it has a
// pooled backing of its own, which the pool reuses once the frames that read it have retired.

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace org {
class Buffer;
struct BufferVersion;
class VersionedBuffer;
}

namespace org::services {

class BackingPool;
class CommitUploads;

/** @brief One structured buffer of words with late-bound versions, so a reader on another queue waits for the upload that fills one. */
class PublishedWords {
public:
    struct Publication {
        // Holds the backing. Keep it while the upload may still be recorded and while the GPU may read the words.
        std::shared_ptr<const BufferVersion> version;
        std::uint32_t srv = 0;  // the backing's index in the heap
    };

    PublishedWords() = default;
    /**
     * @brief pool may serve several PublishedWords, and its backings must have an SRV. standIn is what the readers' declarations resolve
     * to (VersionedBuffer::CreateLateBound). name is the backings'.
     */
    PublishedWords(std::shared_ptr<BackingPool> pool, std::shared_ptr<Buffer> standIn, std::string name);

    /** @brief The pool's acquirer thread. Uploads words into a backing and makes it the current version. Throws std::runtime_error without one. */
    [[nodiscard]] Publication Publish(CommitUploads& uploads, std::span<const std::uint32_t> words);
    /** @brief What the readers declare. */
    [[nodiscard]] const std::shared_ptr<VersionedBuffer>& Versions() const noexcept { return m_versions; }

private:
    std::shared_ptr<BackingPool> m_pool;
    std::shared_ptr<VersionedBuffer> m_versions;
    std::string m_name;
};

} // namespace org::services
