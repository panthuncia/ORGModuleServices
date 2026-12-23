#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <ORGModuleServices/GraphHostBackings.h>
#include <ORGModuleServices/Modules/PublicationService.h>

namespace org::runtime { class IUploadService; }
namespace org::async { class GraphScheduler; }
namespace org::services { class RetirementClock; }

// The publication service over ORGModuleServices' own state graph (async::AsyncStateGraph), for hosts without one of their own
// and for tests. Same semantics as a full host's: versions are built off the frame thread, and a frame binds the version it
// accepted. A version is built into a pooled backing and uploads what changed since that backing was filled, whether the intent
// was writes or a whole image (services::BufferJournal). A new backing, and one of a gpuModified family, is uploaded whole.
// It has no budgets: every posted version is built.
//
// How a host drives it:
// 1. Any thread: modules post intents (IModulePublicationService).
// 2. Owner thread, before it prepares a frame: AcceptPublished. Every family, and every group, whose newest built version is
//    newer than the one frames bind becomes current. A frame prepared after it binds those versions.
// 3. Any thread, when frames complete on the GPU: FramesCompleted. A superseded version's backing is reused only once the
//    frames that may bind it have completed.
namespace org::modules {

class DefaultModulePublicationService final : public IModulePublicationService {
public:
	struct Config {
		// Required: fills versions (org::Runtime::Uploads, GraphHost::RetainUploads).
		std::shared_ptr<runtime::IUploadService> uploads;
		// Makes and retires backings through the graph host (GraphHostBackingHooks). Empty: backings are made without one, and
		// dropped on the releasing thread.
		services::GraphHostAccess host;
		// Runs the builds. Null: a TbbScheduler of the service's own, for hosts without one (a process should have only one).
		std::shared_ptr<async::GraphScheduler> scheduler;
		// The host's frames in flight: a superseded backing is kept for 2 * framesInFlight + 1 completed frames.
		uint32_t framesInFlight = 2;
	};

	explicit DefaultModulePublicationService(Config config);
	~DefaultModulePublicationService() override;
	DefaultModulePublicationService(const DefaultModulePublicationService&) = delete;
	DefaultModulePublicationService& operator=(const DefaultModulePublicationService&) = delete;

	GroupId CreateGroup(std::string name) override;
	FamilyId RegisterFamily(BufferFamilyDesc desc, GroupId group = kNoGroup) override;
	void Post(FamilyId family, BufferIntent intent) override;
	void PostGroup(GroupId group, std::vector<std::pair<FamilyId, BufferIntent>> intents) override;
	std::shared_ptr<IResourceResolver> Resolver(FamilyId family) override;

	// Owner thread, at the frame boundary: makes the newest built versions current (see above). Returns how many families
	// changed version.
	size_t AcceptPublished();
	// Any thread: every frame up to `frame` (the host's count, from 1) completed on the GPU.
	void FramesCompleted(uint64_t frame);

	// What a frame prepared now binds of a family: the accepted version's elements, capacity and revision (0 before the first).
	struct Accepted {
		uint64_t revision = 0;
		uint64_t elementCount = 0;
		uint64_t capacity = 0;
	};
	Accepted CurrentVersion(FamilyId family) const;
	// Versions posted and not yet accepted or dropped, over all families. For tests and diagnostics.
	size_t Pending() const;

private:
	struct State;
	std::shared_ptr<State> m_state;
};

} // namespace org::modules
