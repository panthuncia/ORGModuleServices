#include <ORGModuleServices/Host/PublishedGraphResources.h>

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/RenderGraph/RenderGraphExtension.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/GloballyIndexedResource.h>
#include <Resources/ResourceIdentifier.h>
#include <Resources/VersionedResource.h>
#include <Resources/VersionedTexture.h>

#include <atomic>
#include <exception>
#include <format>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace org::services::host {

namespace {
constexpr std::string_view kArea = "published resources";

struct Entry {
    std::string id;
    // A plain resource. Null for a slot, whose versions the entry never holds: a version held here would outlive its
    // replacement for the session.
    std::shared_ptr<org::Resource> resource;
    // A versioned texture's slot. Every graph registers it as the id's resolver, so a resize is a new version, not a new resource.
    std::shared_ptr<org::VersionedTexture> slot;
    std::shared_ptr<org::VersionedBuffer> bufferSlot;  // the same for a versioned buffer
    std::optional<org::SRVViewType> view;              // none means the primary view
    bool published = false;
    std::weak_ptr<const void> alive;
};

/** @brief What every graph build registers. Immutable once stored. */
struct Snapshot {
    struct Registered {
        std::string id;
        std::shared_ptr<org::Resource> resource;           // null for a slot, as Entry's
        std::shared_ptr<org::VersionedTexture> slot;       // registered as the id's resolver in place of resource
        std::shared_ptr<org::VersionedBuffer> bufferSlot;  // the same for a buffer
        // Read by a build's ShaderResourceVariant and ShaderResourceIndex, which may run off the render owner.
        std::optional<org::SRVViewType> view;
        bool published = false;
    };
    std::vector<Registered> resources;
    // Each id's position in resources. Its keys point into resources, which never changes once stored.
    std::unordered_map<std::string_view, std::uint32_t> index;

    const Registered* Find(std::string_view id) const {
        const auto found = index.find(id);
        return found != index.end() ? &resources[found->second] : nullptr;
    }
};

/** @brief A string map key that finds by string_view without a copy. */
struct IdHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view id) const noexcept { return std::hash<std::string_view>{}(id); }
};

std::atomic<std::uint64_t> g_instances{0};
}  // namespace

struct PublishedGraphResources::State {
    PublishedGraphResources::Desc desc;
    std::uint64_t instance = 0;  // tells this object's per-thread views apart from another's
    std::vector<Entry> entries;
    // Each entry's position. Entries are only appended, so a position stays valid.
    std::unordered_map<std::string, std::uint32_t, IdHash, std::equal_to<>> entryIndex;
    std::atomic<bool> built{false};  // a graph was built, so no id may be added any more
    // Atomic so an extension made off the render owner still reads a whole snapshot.
    std::atomic<std::shared_ptr<const Snapshot>> snapshot;
    // Bumped after each snapshot store, so a thread can keep its last load while it holds.
    std::atomic<std::uint64_t> snapshotGeneration{0};
    // Bumped by every change to an entry (Publish, NoteHostChange). Render owner.
    std::uint64_t entriesSerial = 0;
    // The first thread to use the entries while the owner is not checked (Desc::ownerChecked), and whether another was logged.
    std::atomic<std::thread::id> owner{};
    std::atomic<bool> ownerLogged{false};
};

namespace {
using State = PublishedGraphResources::State;

/** @brief One thread's view of one PublishedGraphResources. */
struct ThreadView {
    std::uint64_t instance = 0;
    // The snapshot the graph being built on this thread registers. Weak, so a thread's last build pins nothing.
    std::weak_ptr<const Snapshot> building;
    // This thread built a graph. Outside a build it reads the latest snapshot, never the live entries, which are the render
    // owner's. The render owner reads the latest snapshot too once it has built one, and it holds every publish.
    bool buildThread = false;
    // The last snapshot this thread loaded, while snapshotGeneration stays the same.
    std::uint64_t generation = ~0ull;
    std::shared_ptr<const Snapshot> latest;
};

ThreadView& ViewOf(const State& state) {
    thread_local std::vector<ThreadView> t_views;
    for (auto& view : t_views)
        if (view.instance == state.instance)
            return view;
    auto& view = t_views.emplace_back();
    view.instance = state.instance;
    return view;
}

std::string ThreadText(std::thread::id id) {
    std::ostringstream text;
    text << id;
    return text.str();
}

/** @brief The snapshot of the last publish. Any thread. Null before the first. */
std::shared_ptr<const Snapshot> LatestSnapshot(const State& state) {
    // The atomic load locks, and readers ask hundreds of times a frame. Keep the last one while it is current.
    auto& view = ViewOf(state);
    const std::uint64_t generation = state.snapshotGeneration.load(std::memory_order_acquire);
    if (generation != view.generation) {
        view.latest = state.snapshot.load(std::memory_order_acquire);
        view.generation = generation;
    }
    return view.latest;
}

/** @brief The snapshot this thread's lookups read: the build's, or the latest on a thread that built. Null: the live entries. */
std::shared_ptr<const Snapshot> ThreadSnapshot(const State& state) {
    auto& view = ViewOf(state);
    if (auto building = view.building.lock())
        return building;
    return view.buildThread ? LatestSnapshot(state) : nullptr;
}

/**
 * @brief The entries are not locked, so only the thread that owns rendering uses them. Fatal off it when the owner is checked.
 * Otherwise the first user owns them, and another is logged once.
 */
void CheckThread(State& state) {
    const auto& hooks = state.desc.hooks;
    if (!state.desc.ownerChecked || state.desc.ownerChecked()) {
        if (!hooks.IsRenderOwner())
            hooks.Fail(kArea, std::format("used on thread {}, which does not own rendering: the entries are not locked",
                                          ThreadText(std::this_thread::get_id())));
        return;
    }
    const auto self = std::this_thread::get_id();
    std::thread::id owner{};
    if (state.owner.compare_exchange_strong(owner, self, std::memory_order_relaxed) || owner == self)
        return;
    if (!state.ownerLogged.exchange(true, std::memory_order_relaxed))
        hooks.Log(LogLevel::Critical, std::format("PublishedResources used on thread {}, not the render thread {}: its entries are not locked",
                                                  ThreadText(self), ThreadText(owner)));
}

Entry* Find(State& state, std::string_view id) {
    CheckThread(state);
    const auto found = state.entryIndex.find(id);
    return found != state.entryIndex.end() ? &state.entries[found->second] : nullptr;
}

bool Active(const State& state) { return state.desc.hooks.Host() != nullptr; }

/** @brief Registers every entry with each graph built. */
class PublishedExtension final : public org::IRenderGraphExtension {
public:
    PublishedExtension(std::shared_ptr<State> state, std::shared_ptr<const Snapshot> snapshot)
        : m_state(std::move(state)), m_snapshot(std::move(snapshot)) {}

    // A build's snapshot ends with the build: a thread that kept it would never see a later publish.
    void FinishBuild(org::RenderGraph&) override {
        auto& view = ViewOf(*m_state);
        view.building.reset();
        view.buildThread = true;
    }

    void PrepareForBuild(org::RenderGraph& graph) override {
        ViewOf(*m_state).building = m_snapshot;
        m_state->built.store(true, std::memory_order_release);
        if (!m_snapshot)
            return;
        for (const auto& entry : m_snapshot->resources) {
            const org::ResourceIdentifier id(entry.id);
            if (!entry.slot && !entry.bufferSlot)
                graph.RegisterResource(id, entry.resource);
            else if (graph._resolverMap.contains(id))  // the producer's own registration may have come first
                continue;
            else if (entry.slot)
                graph.RegisterResolver(id, entry.slot);
            else
                graph.RegisterResolver(id, entry.bufferSlot);
        }
    }

    void GatherStructuralPasses(org::RenderGraph&, std::vector<org::ExternalPassDesc>&) override {}

private:
    std::shared_ptr<State> m_state;
    std::shared_ptr<const Snapshot> m_snapshot;
};

/** @brief Stores the entries for the next builds. */
void StoreSnapshot(State& state) {
    auto snapshot = std::make_shared<Snapshot>();
    for (const auto& entry : state.entries)
        snapshot->resources.push_back({entry.id, entry.resource, entry.slot, entry.bufferSlot, entry.view, entry.published});
    snapshot->index.reserve(snapshot->resources.size());
    for (std::uint32_t i = 0; i < snapshot->resources.size(); ++i)
        snapshot->index.try_emplace(snapshot->resources[i].id, i);
    state.snapshot.store(std::move(snapshot), std::memory_order_release);
    state.snapshotGeneration.fetch_add(1, std::memory_order_acq_rel);
}

std::shared_ptr<org::Resource> CurrentOf(const Entry& entry) {
    if (entry.slot)
        return entry.slot->CurrentResource();
    if (entry.bufferSlot)
        return entry.bufferSlot->Get();
    return entry.resource;
}

/** @brief During a graph build on this thread, whether its snapshot holds id. Empty outside a build. */
std::optional<bool> InBuildingSnapshot(const State& state, std::string_view id) {
    const auto snapshot = ThreadSnapshot(state);
    if (!snapshot)
        return std::nullopt;
    return snapshot->Find(id) != nullptr;
}

/** @brief What ShaderResourceIndex and ShaderResourceVariant read for one id. */
struct IndexSource {
    std::shared_ptr<org::Resource> current;
    std::optional<org::SRVViewType> view;
    bool found = false;
    bool published = false;
};

/** @brief During a build, from the snapshot that graph registers. Otherwise from the live entries, on the render owner. */
IndexSource IndexSourceOf(State& state, std::string_view id) {
    if (const auto snapshot = ThreadSnapshot(state)) {
        const auto* found = snapshot->Find(id);
        if (!found)
            return {};
        std::shared_ptr<org::Resource> current = found->resource;
        if (found->slot)
            current = found->slot->CurrentResource();
        else if (found->bufferSlot)
            current = found->bufferSlot->Get();
        return {std::move(current), found->view, true, found->published};
    }
    const auto* entry = Find(state, id);
    if (!entry)
        return {};
    return {CurrentOf(*entry), entry->view, true, entry->published};
}
}  // namespace

PublishedGraphResources::PublishedGraphResources(Desc desc) : m_state(std::make_shared<State>()) {
    m_state->desc = std::move(desc);
    m_state->instance = g_instances.fetch_add(1, std::memory_order_relaxed) + 1;
}

PublishedGraphResources::~PublishedGraphResources() = default;

bool PublishedGraphResources::Publish(std::string_view id, const Source& source, std::optional<org::SRVViewType> view) {
    auto& state = *m_state;
    const auto& hooks = state.desc.hooks;
    auto* entry = Find(state, id);
    // A slot's entry holds no version. Its readers follow the slot (CurrentOf).
    auto resource = source.slot || source.bufferSlot ? nullptr : source.resource;
    // The same resource or a new version of the same slot needs no build.
    if (entry && ((entry->resource && entry->resource == resource) || (entry->slot && entry->slot == source.slot) ||
                  (entry->bufferSlot && entry->bufferSlot == source.bufferSlot))) {
        // A publish of what the entry already holds changes no answer, so lookups keep theirs.
        const bool sameAlive = !entry->alive.owner_before(source.alive) && !source.alive.owner_before(entry->alive);
        if (entry->resource != resource || !sameAlive || !entry->published)
            ++state.entriesSerial;
        entry->resource = std::move(resource);
        entry->alive = source.alive;
        if (!std::exchange(entry->published, true)) {
            StoreSnapshot(state);
            hooks.Log(LogLevel::Info, std::format("'{}' published again", id));
        }
        return true;
    }
    // Another resource under a published id would rebuild every graph that holds it, and its readers would bind two
    // resources across one build. Declare the id once and let its versions follow the settings.
    if (entry) {
        const auto held = CurrentOf(*entry);
        hooks.Fail(kArea, std::format("'{}' is already published as {}; {} cannot replace it (declare the id once, at setup)", id,
                                      held ? held->GetName() : std::string("another resource"), source.name));
    }
    if (state.built.load(std::memory_order_acquire))
        hooks.Fail(kArea, std::format("'{}' is published after the first graph build, so the passes that read it were built without it "
                                      "(publish it at setup)",
                                      id));
    ++state.entriesSerial;
    entry = &state.entries.emplace_back(Entry{.id = std::string(id)});
    state.entryIndex.try_emplace(entry->id, static_cast<std::uint32_t>(state.entries.size() - 1));
    entry->resource = std::move(resource);
    entry->slot = source.slot;
    entry->bufferSlot = source.bufferSlot;
    entry->view = view;
    entry->published = true;
    entry->alive = source.alive;
    StoreSnapshot(state);
    if (auto* host = hooks.Host(); host && !host->HasExtension(state.desc.extensionId))
        host->AddExtension(state.desc.extensionId, [owner = m_state]() -> std::unique_ptr<org::IRenderGraphExtension> {
            return std::make_unique<PublishedExtension>(owner, owner->snapshot.load(std::memory_order_acquire));
        });
    hooks.Log(LogLevel::Info, std::format("'{}' published to every epoch's graph ({})", id, source.name));
    return true;
}

void PublishedGraphResources::NoteHostChange() { ++m_state->entriesSerial; }

void PublishedGraphResources::CheckOwner() const { CheckThread(*m_state); }

bool PublishedGraphResources::IsPublished(std::string_view id) const {
    auto& state = *m_state;
    // During a build, possibly on another thread, read the snapshot that graph registers, never the live entries.
    if (const auto building = InBuildingSnapshot(state, id))
        return *building && Active(state);
    const auto* entry = Find(state, id);
    return entry && entry->published && Active(state);
}

bool PublishedGraphResources::IsRegistered(std::string_view id) const {
    const auto& state = *m_state;
    auto snapshot = ViewOf(state).building.lock();
    if (!snapshot)
        snapshot = LatestSnapshot(state);
    return snapshot && snapshot->Find(id) && Active(state);
}

bool PublishedGraphResources::ShaderResourceIndex(std::string_view id, std::uint32_t& index, std::source_location where) const {
    auto& state = *m_state;
    // A pass's Declare reads it during a build, which may run on the build thread.
    const auto source = IndexSourceOf(state, id);
    if (!source.published || !Active(state))
        return false;
    if (state.desc.onIndexRead)
        state.desc.onIndexRead(id, where);
    const auto* indexed = dynamic_cast<const org::GloballyIndexedResource*>(source.current.get());
    if (!indexed)
        return false;
    try {
        if (source.view) {
            if (indexed->GetNumSRVSlices(*source.view) == 0 || indexed->GetNumSRVMipLevels(*source.view) == 0)
                return false;
            index = indexed->GetSRVInfo(*source.view, 0, 0).slot.index;
        } else {
            // Throws for a resource without a primary view.
            if (indexed->GetNumSRVSlices() == 0 || indexed->GetNumSRVMipLevels() == 0)
                return false;
            index = indexed->GetSRVInfo(0).slot.index;
        }
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool PublishedGraphResources::StencilResourceIndex(std::string_view id, std::uint32_t& index, std::source_location where) const {
    auto& state = *m_state;
    const auto source = IndexSourceOf(state, id);
    if (!source.published || !Active(state))
        return false;
    if (state.desc.onIndexRead)
        state.desc.onIndexRead(id, where);
    const auto* indexed = dynamic_cast<const org::GloballyIndexedResource*>(source.current.get());
    if (!indexed)
        return false;
    try {
        if (indexed->GetNumSRVSlices(org::SRVViewType::Texture2DStencil) == 0 ||
            indexed->GetNumSRVMipLevels(org::SRVViewType::Texture2DStencil) == 0)
            return false;
        index = indexed->GetSRVInfo(org::SRVViewType::Texture2DStencil, 0, 0).slot.index;
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool PublishedGraphResources::IsVersioned(std::string_view id) const {
    auto& state = *m_state;
    if (const auto snapshot = ThreadSnapshot(state)) {
        const auto* found = snapshot->Find(id);
        return found && (found->slot || found->bufferSlot);
    }
    const auto* entry = Find(state, id);
    return entry && (entry->slot || entry->bufferSlot);
}

std::uint32_t PublishedGraphResources::ShaderResourceVariant(std::string_view id) const {
    const auto source = IndexSourceOf(*m_state, id);
    return source.found && source.view ? static_cast<std::uint32_t>(*source.view) : UINT32_MAX;
}

std::uint64_t PublishedGraphResources::ResourceIdOf(std::string_view id) const {
    const auto source = IndexSourceOf(*m_state, id);
    return source.published && source.current ? source.current->GetGlobalResourceID() : 0;
}

const org::IVersionedResource* PublishedGraphResources::VersionedSlotOf(std::string_view id) const {
    const auto* entry = Find(*m_state, id);
    if (!entry)
        return nullptr;
    if (entry->slot)
        return entry->slot.get();
    return entry->bufferSlot.get();
}

std::uint64_t PublishedGraphResources::Serial() const {
    // Both only grow, so their sum changes whenever either does.
    const auto& state = *m_state;
    return state.entriesSerial + state.snapshotGeneration.load(std::memory_order_acquire);
}

std::unique_ptr<org::IRenderGraphExtension> PublishedGraphResources::MakeExtension() const {
    return std::make_unique<PublishedExtension>(m_state, m_state->snapshot.load(std::memory_order_acquire));
}

}  // namespace org::services::host
