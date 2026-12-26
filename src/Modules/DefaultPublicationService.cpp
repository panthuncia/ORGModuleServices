#include <ORGModuleServices/Modules/DefaultPublicationService.h>
#include <ORGModuleServices/Modules/DefaultModuleHost.h>

#include <ORGModuleServices/Async/StateGraph.h>
#include <ORGModuleServices/Async/TbbScheduler.h>
#include <ORGModuleServices/Async/VersionedBufferFamily.h>
#include <ORGModuleServices/Async/VersionedBufferProducer.h>
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/BufferJournal.h>
#include <ORGModuleServices/VersionedBufferBuild.h>

#include "Render/Runtime/IUploadService.h"
#include "Resources/Buffers/VersionedBuffer.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <unordered_set>

namespace org::modules {

namespace {

using Binding = async::DefaultStateGraphTypes;
using Graph = async::AsyncStateGraph;
using Family = services::VersionedBufferFamily<Binding>;
using VersionHandle = Binding::ArtifactVersionHandle;

// Every family's versions are one artifact kind, told apart by the family id in the address (primaryID).
constexpr Binding::ArtifactKind kModuleBufferKind = 0;

// Changed ranges a family's journal keeps for backings that lag behind: one older than that is written whole.
constexpr size_t kJournalWrites = 1024;

// What VersionedBufferFamily submits through: the graph's latest-intent submission, one intent at a time.
struct Requests {
	Graph& graph;
	Binding::ArtifactRequestResult SubmitLatest(Binding::ArtifactIntent intent) {
		std::vector<Binding::ArtifactIntent> intents;
		intents.push_back(std::move(intent));
		auto results = graph.SubmitLatestIntentBatch(std::move(intents));
		return results.empty() ? Binding::ArtifactRequestResult{} : results.front();
	}
};

bool Terminal(async::ArtifactReadiness readiness) {
	return readiness == async::ArtifactReadiness::Superseded || readiness == async::ArtifactReadiness::Cancelled
		|| readiness == async::ArtifactReadiness::Failed;
}

const char* StatusName(async::ArtifactRequestStatus status) {
	switch (status) {
	case async::ArtifactRequestStatus::Accepted: return "accepted";
	case async::ArtifactRequestStatus::AlreadyDesired: return "already desired";
	case async::ArtifactRequestStatus::StaleRevision: return "stale revision";
	case async::ArtifactRequestStatus::ConflictingRevision: return "conflicting revision";
	case async::ArtifactRequestStatus::MissingFingerprint: return "missing fingerprint";
	case async::ArtifactRequestStatus::TypeMismatch: return "type mismatch";
	case async::ArtifactRequestStatus::ShuttingDown: return "shutting down";
	}
	return "unknown";
}

} // namespace

struct DefaultModulePublicationService::State {
	struct FamilyState {
		BufferFamilyDesc desc;
		GroupId group = kNoGroup;
		std::unique_ptr<Family> family;
		std::shared_ptr<VersionedBuffer> resolver;
		// The contents intents apply to, and what each changed. Not for a GPU-written or GPU-modified family, whose backings hold
		// something else than what was uploaded.
		std::unique_ptr<services::BufferJournal> journal;
		std::vector<std::byte> image;  // gpuModified: the CPU image writes apply to
		uint64_t revision = 0;          // of the last posted version
		uint64_t capacity = 0;          // of the last posted version
		std::deque<VersionHandle> pending;  // posted, not accepted yet (a family without a group), oldest first
		std::shared_ptr<const services::PublishedBufferVersion> accepted;
	};
	struct GroupState {
		std::string name;
		std::vector<FamilyId> members;
		// One posted version per member per PostGroup, oldest first.
		std::deque<std::vector<std::pair<FamilyId, VersionHandle>>> batches;
	};

	Config config;
	std::shared_ptr<async::GraphScheduler> scheduler;
	std::shared_ptr<async::TbbScheduler> ownScheduler;
	std::shared_ptr<services::RetirementClock> clock = std::make_shared<services::RetirementClock>();
	std::unique_ptr<Graph> graph;
	mutable std::mutex mutex;
	std::vector<FamilyState> families;  // FamilyId - 1
	std::vector<GroupState> groups;     // GroupId - 1
	std::map<std::string, std::shared_ptr<services::BackingPool>> pools;

	FamilyState& FamilyOf(FamilyId id) {
		if (id == 0 || id > families.size()) throw std::invalid_argument("Publication service: unknown family " + std::to_string(id));
		return families[id - 1];
	}
	const FamilyState& FamilyOf(FamilyId id) const { return const_cast<State*>(this)->FamilyOf(id); }

	std::shared_ptr<services::BackingPool> MakePool(std::string name) const {
		auto hooks = services::GraphHostBackingHooks(config.host);
		// Builds acquire on the scheduler's strand, and a journal reads the pool's oldest contents when a version is accepted.
		hooks.exclusive = [mutex = std::make_shared<std::mutex>()](const std::function<void()>& body) {
			std::scoped_lock lock(*mutex);
			body();
		};
		return services::BackingPool::Create(std::move(hooks), clock,
			{ .name = std::move(name), .framesInFlight = config.framesInFlight, .spareFree = services::PerFrameSpares(config.framesInFlight) });
	}

	std::shared_ptr<services::BackingPool> PoolFor(const std::string& hint) {
		auto& pool = pools[hint];
		if (!pool) pool = MakePool(hint.empty() ? std::string("Module publications") : hint);
		return pool;
	}

	// Throws when the intent does not fit the family.
	static void Check(const FamilyState& f, const BufferIntent& intent) {
		const uint64_t stride = f.desc.elementStride;
		const auto fail = [&](const std::string& why) {
			throw std::invalid_argument("Publication service: family '" + f.desc.name + "': " + why);
		};
		if (f.desc.gpuWritten && (!intent.image.empty() || !intent.writes.empty())) fail("a gpuWritten family takes no contents");
		if (!intent.image.empty() && !intent.writes.empty()) fail("an intent has an image or writes, not both");
		if (!intent.image.empty() && intent.image.size() != intent.elementCount * stride)
			fail("the image has " + std::to_string(intent.image.size()) + " bytes, not elementCount * elementStride");
		for (const auto& write : intent.writes)
			if (write.byteOffset > intent.elementCount * stride || write.bytes.size() > intent.elementCount * stride - write.byteOffset)
				fail("a write ends past the version's elements");
	}

	// Applies a checked intent to the family's image and submits the next version. Mutex held.
	VersionHandle Submit(FamilyState& f, BufferIntent intent) {
		const uint64_t stride = f.desc.elementStride;
		const uint64_t capacity = (std::max)(intent.capacity, f.desc.growth.Next(f.capacity, intent.elementCount));
		Requests requests{ *graph };
		Binding::ArtifactRequestResult result;
		if (f.desc.gpuWritten) {
			result = f.family->RequestGpuWritten(requests, config.uploads, f.revision + 1, intent.elementCount, capacity);
		} else if (f.journal) {
			std::vector<services::BufferJournal::ByteWrite> writes;
			if (!intent.image.empty()) writes.push_back({ 0, intent.image });
			else for (const auto& write : intent.writes) writes.push_back({ write.byteOffset, write.bytes });
			const uint64_t revision = f.journal->Commit(writes, intent.elementCount, capacity);
			result = f.family->RequestCapture(requests, config.uploads, revision, f.journal->CaptureDesired());
		} else {
			if (!intent.image.empty()) f.image = std::move(intent.image);
			else {
				f.image.resize(intent.elementCount * stride);
				for (const auto& write : intent.writes)
					if (!write.bytes.empty()) std::memcpy(f.image.data() + write.byteOffset, write.bytes.data(), write.bytes.size());
			}
			result = f.family->RequestSnapshot(requests, config.uploads, f.revision + 1, f.image, intent.elementCount, capacity);
		}
		if (!result) {
			throw std::runtime_error("Publication service: family '" + f.desc.name + "': the version was refused ("
				+ StatusName(result.status) + ")");
		}
		++f.revision;
		f.capacity = capacity;
		return result.Handle();
	}

	// The version's built buffer, when it is ready on the GPU. Null while it builds, or when it ended without one.
	std::shared_ptr<const services::PublishedBufferVersion> Built(const VersionHandle& handle, bool& terminal) const {
		const auto snapshot = graph->Snapshot(handle.version);
		terminal = Terminal(snapshot.readiness);
		if (snapshot.readiness != async::ArtifactReadiness::GpuReady && snapshot.readiness != async::ArtifactReadiness::Published) return nullptr;
		return snapshot.payload.template Get<services::PublishedBufferVersion>();
	}

	// Owner thread: the version becomes the one frames bind.
	void Adopt(FamilyState& f, const VersionHandle& handle, std::shared_ptr<const services::PublishedBufferVersion> version) {
		f.family->Acknowledge(version);
		if (f.journal) f.journal->Acknowledge(version);
		// The version owns its backing's lease: the backing returns to its pool when the last frame that binds it lets it go.
		f.resolver->Publish(version->resource, version);
		graph->MarkPublished(handle.version);
		f.accepted = std::move(version);
	}
};

DefaultModulePublicationService::DefaultModulePublicationService(Config config) : m_state(std::make_shared<State>()) {
	if (!config.uploads) throw std::invalid_argument("DefaultModulePublicationService needs an upload service (Config::uploads)");
	m_state->config = std::move(config);
	m_state->scheduler = m_state->config.scheduler;
	if (!m_state->scheduler) {
		// The default worker count: a smaller one would lower oneTBB's thread limit for the whole process. The builds still run
		// one at a time, on the scheduler's Coordinator strand (class {0, 0}).
		m_state->ownScheduler = std::make_shared<async::TbbScheduler>();
		m_state->scheduler = m_state->ownScheduler;
	}
	m_state->graph = std::make_unique<Graph>(m_state->scheduler, "ModulePublications");
	const Binding::ArtifactKind kinds[] = { kModuleBufferKind };
	services::RegisterVersionedBufferProducer<Binding>(*m_state->graph, kinds, 0u, 0u, "Module buffer version");
}

DefaultModulePublicationService::~DefaultModulePublicationService() {
	// Builds finish or stop before the families, pools and scheduler they use go.
	m_state->graph->Shutdown();
	if (m_state->ownScheduler) m_state->ownScheduler->Shutdown();
}

DefaultModulePublicationService::GroupId DefaultModulePublicationService::CreateGroup(std::string name) {
	std::scoped_lock lock(m_state->mutex);
	m_state->groups.push_back({ std::move(name), {}, {} });
	return static_cast<GroupId>(m_state->groups.size());
}

DefaultModulePublicationService::FamilyId DefaultModulePublicationService::RegisterFamily(BufferFamilyDesc desc, GroupId group) {
	if (desc.elementStride == 0) throw std::invalid_argument("Publication service: family '" + desc.name + "' has no element stride");
	if (desc.gpuWritten && desc.gpuModified)
		throw std::invalid_argument("Publication service: family '" + desc.name + "': gpuWritten or gpuModified, not both");
	std::scoped_lock lock(m_state->mutex);
	if (group != kNoGroup && group > m_state->groups.size())
		throw std::invalid_argument("Publication service: family '" + desc.name + "': unknown group " + std::to_string(group));
	const auto id = static_cast<FamilyId>(m_state->families.size() + 1);
	State::FamilyState f;
	f.group = group;
	services::BackingFlags flags;
	flags.unorderedAccess = desc.gpuWritten || desc.gpuModified;
	// Frames bind an empty buffer of the policy's minimum until the first version is accepted.
	const services::BackingRequest first{ .capacityClass = (std::max<uint64_t>)(desc.growth.minimum, 1u), .stride = desc.elementStride,
		.flags = flags, .name = desc.name };
	auto allocation = services::AllocateGraphHostBacking(m_state->config.host, first);
	if (!allocation.buffer) throw std::runtime_error("Publication service: family '" + desc.name + "': " + allocation.error);
	f.resolver = VersionedBuffer::Create(std::move(allocation.buffer));
	// A journaled family's pool is its own: a backing's contents are a position in one family's journal.
	const bool journaled = !desc.gpuWritten && !desc.gpuModified;
	auto pool = journaled ? m_state->MakePool(desc.name) : m_state->PoolFor(desc.pool);
	if (journaled) {
		f.journal = std::make_unique<services::BufferJournal>(desc.elementStride);
		f.journal->SetHistoryLimit(kJournalWrites);
		f.journal->SetBackingPool(pool);
	}
	f.family = std::make_unique<Family>(Family::Config{ .address = { kModuleBufferKind, id, 0 }, .debugName = desc.name,
		.elementStride = desc.elementStride, .flags = flags, .gpuWritten = desc.gpuWritten,
		.framesInFlight = m_state->config.framesInFlight, .pool = std::move(pool) });
	f.desc = std::move(desc);
	m_state->families.push_back(std::move(f));
	if (group != kNoGroup) m_state->groups[group - 1].members.push_back(id);
	return id;
}

void DefaultModulePublicationService::Post(FamilyId family, BufferIntent intent) {
	std::scoped_lock lock(m_state->mutex);
	auto& f = m_state->FamilyOf(family);
	if (f.group != kNoGroup) throw std::invalid_argument("Publication service: family '" + f.desc.name + "' is in a group: post with PostGroup");
	State::Check(f, intent);
	f.pending.push_back(m_state->Submit(f, std::move(intent)));
}

void DefaultModulePublicationService::PostGroup(GroupId group, std::vector<std::pair<FamilyId, BufferIntent>> intents) {
	std::scoped_lock lock(m_state->mutex);
	if (group == kNoGroup || group > m_state->groups.size()) throw std::invalid_argument("Publication service: unknown group " + std::to_string(group));
	auto& g = m_state->groups[group - 1];
	std::unordered_set<FamilyId> named;
	for (const auto& [family, intent] : intents) {
		if (std::ranges::find(g.members, family) == g.members.end() || !named.insert(family).second)
			throw std::invalid_argument("Publication service: group '" + g.name + "': family " + std::to_string(family) + " is not a member, or is named twice");
	}
	if (named.size() != g.members.size()) throw std::invalid_argument("Publication service: group '" + g.name + "': every family needs an intent");
	// All of them before the first is applied, so a refused post leaves every family as it was.
	for (const auto& [family, intent] : intents) State::Check(m_state->FamilyOf(family), intent);
	std::vector<std::pair<FamilyId, VersionHandle>> batch;
	for (auto& [family, intent] : intents) batch.emplace_back(family, m_state->Submit(m_state->FamilyOf(family), std::move(intent)));
	g.batches.push_back(std::move(batch));
}

std::shared_ptr<IResourceResolver> DefaultModulePublicationService::Resolver(FamilyId family) {
	std::scoped_lock lock(m_state->mutex);
	return m_state->FamilyOf(family).resolver;
}

size_t DefaultModulePublicationService::AcceptPublished() {
	auto& state = *m_state;
	state.graph->PumpGpuCompletions();
	std::scoped_lock lock(state.mutex);
	size_t changed = 0;
	for (auto& f : state.families) {
		if (f.group != kNoGroup) continue;
		// The newest built version wins. The ones before it, and the ones that ended without a buffer, go.
		for (size_t index = f.pending.size(); index-- > 0;) {
			bool terminal = false;
			auto version = state.Built(f.pending[index], terminal);
			if (!version) continue;
			state.Adopt(f, f.pending[index], std::move(version));
			f.pending.erase(f.pending.begin(), f.pending.begin() + static_cast<std::ptrdiff_t>(index) + 1);
			++changed;
			break;
		}
		while (!f.pending.empty()) {
			bool terminal = false;
			(void)state.Built(f.pending.front(), terminal);
			if (!terminal) break;
			f.pending.pop_front();
		}
	}
	for (auto& g : state.groups) {
		// The newest post whose versions are all built wins, as one set.
		for (size_t index = g.batches.size(); index-- > 0;) {
			std::vector<std::shared_ptr<const services::PublishedBufferVersion>> built;
			for (const auto& [family, handle] : g.batches[index]) {
				bool terminal = false;
				auto version = state.Built(handle, terminal);
				if (!version) break;
				built.push_back(std::move(version));
			}
			if (built.size() != g.batches[index].size()) continue;
			for (size_t member = 0; member < built.size(); ++member) {
				const auto& [family, handle] = g.batches[index][member];
				state.Adopt(state.FamilyOf(family), handle, std::move(built[member]));
				++changed;
			}
			g.batches.erase(g.batches.begin(), g.batches.begin() + static_cast<std::ptrdiff_t>(index) + 1);
			break;
		}
		// A post with a version that ended without a buffer never publishes: a newer post replaces it.
		while (!g.batches.empty()) {
			const bool dropped = std::ranges::any_of(g.batches.front(), [&](const auto& entry) {
				bool terminal = false;
				(void)state.Built(entry.second, terminal);
				return terminal;
			});
			if (!dropped) break;
			g.batches.pop_front();
		}
	}
	return changed;
}

void DefaultModulePublicationService::FramesCompleted(uint64_t frame) {
	m_state->clock->Advance(frame);
}

DefaultModulePublicationService::Accepted DefaultModulePublicationService::CurrentVersion(FamilyId family) const {
	std::scoped_lock lock(m_state->mutex);
	const auto& accepted = m_state->FamilyOf(family).accepted;
	if (!accepted) return {};
	return { accepted->revision, accepted->elementCount, accepted->capacity };
}

DefaultModulePublicationService& DefaultModuleHost::EnablePublication(DefaultModulePublicationService::Config config) {
	m_publication = std::make_shared<DefaultModulePublicationService>(std::move(config));
	return *m_publication;
}

size_t DefaultModulePublicationService::Pending() const {
	std::scoped_lock lock(m_state->mutex);
	size_t pending = 0;
	for (const auto& f : m_state->families) pending += f.pending.size();
	for (const auto& g : m_state->groups) for (const auto& batch : g.batches) pending += batch.size();
	return pending;
}

} // namespace org::modules
