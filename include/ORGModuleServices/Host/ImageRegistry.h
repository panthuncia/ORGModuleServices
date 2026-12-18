#pragma once

// One registry of the graph resource of each image.
// An image has at most one live graph resource, since each resource tracks the image's layout and two would race.
// Registering a second live resource for one image is fatal. Owners retire their resource before its image can go,
// so a reused image handle never finds an old resource.

#include <ORGModuleServices/Host/HostHooks.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace org {
class Resource;
struct TextureDescription;
class VersionedTexture;
}  // namespace org

namespace org::services::host {

/** @brief Any thread. One lock. Entries hold their resource and slot weakly, so the owners decide their lives. */
class ImageRegistry {
public:
    /** @brief Who made the resource, which decides who may take it. */
    enum class Kind : std::uint8_t {
        Import,  // a graph import of an image another owner made. Found by its slot, or by the image
        Made,    // an image the graph made and handed to another API. Importers take it
        Owned,   // a graph-owned texture
    };

    struct Entry {
        std::shared_ptr<org::Resource> resource;
        std::shared_ptr<org::VersionedTexture> slot;           // the slot whose version the resource is, else null
        std::shared_ptr<const org::TextureDescription> views;  // the views the resource has; null when the registrant did not say
        std::string owner;                                      // who registered it, for the logs
        std::string name;                                       // the resource's name, for the logs
        Kind kind = Kind::Import;
    };

    /** @brief Only hooks.fatal is read. */
    explicit ImageRegistry(HostHooks hooks);
    ImageRegistry(const ImageRegistry&) = delete;
    ImageRegistry& operator=(const ImageRegistry&) = delete;

    /**
     * @brief Registers entry.resource as image's graph resource. Registering the same resource again updates its entry: a slot,
     * views, owner or name given replace the old ones, and a kind other than Import replaces the old kind. A second live resource
     * for one image is fatal. Any thread.
     */
    void Register(std::uint64_t image, Entry entry);

    /** @brief Sets the slot of a registered resource; null clears it. Nothing when resource is not registered. Any thread. */
    void SetSlot(const org::Resource* resource, std::shared_ptr<org::VersionedTexture> slot);

    /** @brief image's live entry, or nothing. Any thread. */
    [[nodiscard]] std::optional<Entry> Find(std::uint64_t image);

    /** @brief Forgets resource. Frames may still finish with it, but no lookup finds it. Call it before its image can go. Any thread. */
    void Retire(const org::Resource* resource);

    /**
     * @brief Moves oldImage's entry to newImage: the resource now lives in another image (a relocation). Call it before oldImage can
     * go. An entry of another live resource under newImage is fatal, as in Register. False when oldImage has no entry. Any thread.
     */
    bool Rekey(std::uint64_t oldImage, std::uint64_t newImage);

    /**
     * @brief Rekey for a batch of moves at once: every old entry is taken out first, then each goes in under its new image. One
     * resource of the batch may move into an image another left in the same batch (a defrag pass reuses image handles). An entry
     * of a live resource outside the batch under a new image is fatal, as in Register. Returns the entries moved. Any thread.
     */
    std::size_t RekeyAll(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& moves);

private:
    /** @brief One image's entry. Weak, so the registry never keeps a resource or slot alive. */
    struct Record {
        std::weak_ptr<org::Resource> resource;
        const org::Resource* key = nullptr;
        std::weak_ptr<org::VersionedTexture> slot;
        std::shared_ptr<const org::TextureDescription> views;
        std::string owner;
        std::string name;
        Kind kind = Kind::Import;
    };
    using Records = std::unordered_map<std::uint64_t, Record>;

    void Erase(Records::iterator record);
    void Prune();

    HostHooks m_hooks;
    std::mutex m_mutex;
    Records m_byImage;
    std::unordered_map<const org::Resource*, std::uint64_t> m_imageOf;
    std::size_t m_pruneAt = 256;
};

}  // namespace org::services::host
