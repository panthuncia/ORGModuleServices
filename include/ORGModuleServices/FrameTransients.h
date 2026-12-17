#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Render/RenderGraph/FramePlacement.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/VersionedResource.h>
#include <Resources/VersionedTexture.h>

namespace org::services {

/**
 * @brief The versions a frame placement needs (FrameTransients::MakeVersions), pending until the host attaches the graphs it built
 * for the layout. Graphs built and recorded with it (ResolverCaptureContext::Versions) bind them before they are current.
 */
class PlacementVersions final : public IResourceVersions {
public:
    std::shared_ptr<const BufferVersion> Find(const VersionedBuffer& buffer) const noexcept override;
    std::shared_ptr<const TextureVersion> FindTexture(const VersionedTexture& texture) const noexcept override;
    /** @brief Owner thread, with the attach that adopts the layout: every version becomes its resource's current one. */
    void AdoptAll() const;
    [[nodiscard]] size_t Size() const noexcept { return m_buffers.size() + m_textures.size(); }
    /** @brief Whether the layout's change of this slot (FramePlacementVersion::ChangedVersion::slotID) has its version here. */
    [[nodiscard]] bool Has(uint64_t slotID) const noexcept;

private:
    friend class FrameTransients;
    std::vector<std::pair<std::shared_ptr<VersionedBuffer>, std::shared_ptr<const BufferVersion>>> m_buffers;
    std::vector<std::pair<std::shared_ptr<VersionedTexture>, std::shared_ptr<const TextureVersion>>> m_textures;
};

/**
 * @brief Transients that several epochs' graphs use within a frame, as versioned resources, so a frame placement can move them:
 * their owner makes them here, and the host that adopts placements (GraphHost::ProposedFramePlacement) asks for their versions at
 * the new places. A plain transient of several graphs can't move, since each graph binds it by itself, and keeps memory of its own.
 *
 * The first version has memory of its own until a layout places it. Each version is a new resource from the same factory. Its
 * contents don't carry over: a Transient's are written again before they are read, every frame.
 *
 * Any thread.
 */
class FrameTransients {
public:
    /** @brief Makes the resource, unmaterialized, aliasable and named. Called again for each version, on the thread that asks. */
    using Factory = std::function<std::shared_ptr<Resource>()>;
    /**
     * @brief The versioned resource, a VersionedTexture or a VersionedBuffer by what `make` returns. Graphs register it as a
     * resolver. The owner keeps it; this set only knows it while it lives. Throws for a factory of another kind of resource.
     */
    std::shared_ptr<VersionedResource> Make(Factory make);
    /**
     * @brief For each resource of this set that `changed` names (FramePlacementVersion::ChangedVersions), a new version at its place
     * in `layout`, or in memory of its own when the layout doesn't place it. They are pending, in `into`.
     */
    void MakeVersions(const FramePlacementVersion& layout, std::span<const FramePlacementVersion::ChangedVersion> changed,
        PlacementVersions& into);

private:
    struct Entry {
        std::weak_ptr<VersionedResource> resource;
        Factory make;
    };
    std::mutex m_mutex;
    std::unordered_map<uint64_t, Entry> m_entries;  // by IVersionedResource::SlotID
};

} // namespace org::services
