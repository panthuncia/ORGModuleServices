#pragma once

// Published resources: graph resources a producer shares with the passes of every epoch.
//
// Publishing registers a resource under its id with every epoch's graph, so a pass in any epoch declares a read by that id and
// ORG's sequencer orders it after the producer's write. Nothing is copied. Only resources the graph never aliases may be
// published. A reader earlier in the frame than the producer reads the previous frame. A versioned texture or buffer is
// published as its slot, so its new versions need no build. Publishing never rebuilds a graph that holds the id: another
// resource under a published id is fatal. Publish ids once, at setup; a new id after the first graph build is fatal, since the
// passes that read it were built without it.
//
// The entries are not locked: only the thread that owns rendering uses them (HostHooks::isRenderOwner). A graph build on any
// thread reads the snapshot its graph registers, and a thread that built a graph reads the latest snapshot from then on.

#include <ORGModuleServices/Host/HostHooks.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>

namespace org {
class IRenderGraphExtension;
class IVersionedResource;
class Resource;
class VersionedBuffer;
class VersionedTexture;
enum class SRVViewType : int;
}  // namespace org

namespace org::services::host {

class PublishedGraphResources {
public:
    struct Desc {
        /** @brief host (the extension is added to it at the first publish; null: the graph is inactive), isRenderOwner, fatal, log. */
        HostHooks hooks;
        /** @brief The id the extension is registered under on the host (GraphHost::AddExtension). */
        std::string extensionId = "org.host.published-resources";
        /** @brief ShaderResourceIndex and StencilResourceIndex read id outside a declaration, at where. Optional. */
        std::function<void(std::string_view id, const std::source_location& where)> onIndexRead;
        /**
         * @brief Whether use off the render owner is fatal. Otherwise the first thread to use the entries owns them, and another is
         * logged once. Empty: always fatal.
         */
        std::function<bool()> ownerChecked;
    };

    /** @brief What an entry is published from: one of a plain resource, a versioned texture slot or a versioned buffer slot. */
    struct Source {
        std::string_view name;                             // for the logs
        std::shared_ptr<org::Resource> resource;           // a plain resource; ignored with a slot
        std::shared_ptr<org::VersionedTexture> slot;       // a new version of it is not a new resource
        std::shared_ptr<org::VersionedBuffer> bufferSlot;  // the same for a buffer
        std::weak_ptr<const void> alive;                   // the producer's lifetime; a new one counts as a change (Serial)
    };

    explicit PublishedGraphResources(Desc desc);
    ~PublishedGraphResources();
    PublishedGraphResources(const PublishedGraphResources&) = delete;
    PublishedGraphResources& operator=(const PublishedGraphResources&) = delete;

    /**
     * @brief Render owner. Publishes source under id for every epoch's graph; view picks the whole-resource SRV ShaderResourceIndex
     * reads (none: the primary view). Publishing the same resource or slot again changes no graph. Another resource under a
     * published id, or a new id after the first graph build, is fatal. The first publish adds the extension to the host.
     */
    bool Publish(std::string_view id, const Source& source, std::optional<org::SRVViewType> view);

    /** @brief Render owner. The host changed what it keeps beside an entry, so Serial changes. */
    void NoteHostChange();

    /** @brief Render owner. Fatal (or logged, see Desc::ownerChecked) when the calling thread does not own rendering. */
    void CheckOwner() const;

    /** @brief Whether id is published and the graph is active. During a build, from its snapshot. */
    [[nodiscard]] bool IsPublished(std::string_view id) const;

    /** @brief Any thread. Whether id is in the snapshot every graph registers, so a pass may declare it, and the graph is active. */
    [[nodiscard]] bool IsRegistered(std::string_view id) const;

    /**
     * @brief The bindless index of id's whole-resource SRV. Not a declaration: Desc::onIndexRead is told. False when id is not
     * published or has no such view, or the graph is inactive. During a build it reads that graph's snapshot, so any thread.
     */
    bool ShaderResourceIndex(std::string_view id, std::uint32_t& index, std::source_location where = std::source_location::current()) const;

    /** @brief The bindless index of id's stencil SRV (SRVViewType::Texture2DStencil), as ShaderResourceIndex. */
    bool StencilResourceIndex(std::string_view id, std::uint32_t& index, std::source_location where = std::source_location::current()) const;

    /** @brief Whether id's resolver is a versioned slot, whose descriptor follows its versions. During a build, its snapshot. */
    [[nodiscard]] bool IsVersioned(std::string_view id) const;

    /** @brief The global resource ID of the resource ShaderResourceIndex reads for id, or 0. During a build, its snapshot. */
    [[nodiscard]] std::uint64_t ResourceIdOf(std::string_view id) const;

    /** @brief The view variant ShaderResourceIndex hands out for id, or UINT32_MAX for a primary view or an unknown id. */
    [[nodiscard]] std::uint32_t ShaderResourceVariant(std::string_view id) const;

    /**
     * @brief Render owner. Changes with every publish that changes an entry, every stored snapshot and NoteHostChange. A lookup's
     * answer holds while this stays the same, and for a versioned id while its slot's CurrentNumber does.
     */
    [[nodiscard]] std::uint64_t Serial() const;

    /** @brief Render owner. id's versioned slot, or null for a plain resource or an unknown id. An entry keeps its slot for good. */
    [[nodiscard]] const org::IVersionedResource* VersionedSlotOf(std::string_view id) const;

    /** @brief The extension that registers every entry with a graph, for a host that registers extensions itself. */
    [[nodiscard]] std::unique_ptr<org::IRenderGraphExtension> MakeExtension() const;

    struct State;

private:
    std::shared_ptr<State> m_state;
};

}  // namespace org::services::host
