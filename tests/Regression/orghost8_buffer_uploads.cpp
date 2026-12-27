// Review round 8, area orghost, finding orghost-F7: BuildVersionedBuffer, a version that uploads nothing on a backing whose last
// version's upload is still queued.
//
// Three versions of one buffer share the pool's only backing: rows, then none (the table was emptied), then rows again, each let go
// before its upload was submitted. The third must hold its own rows once every upload that was not cancelled has run.
// Expected: VersionedBufferBuild.h, BuildVersionedBuffer ("those not submitted yet are cancelled first, as no version names them any
// more") and HeldEpoch in VersionedBufferBuild.cpp (in one batch the old upload "would have no order against" the new ones). The
// uploader here runs a batch's uploads last to first, which that allows.
// Control: the same without the empty version, where the old upload is cancelled.
// CPU only: the uploader is a stand-in after tests/Buffers/VersionedBufferBuildTests.cpp, and backings carry buffer pointers that are
// never dereferenced.
// Returns 0: passed, 1: the bug, 2: the control or the setup failed.

#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/BufferImage.h>
#include <ORGModuleServices/VersionedBufferBuild.h>

#include "Render/Runtime/IUploadService.h"
#include "Render/Runtime/StreamingUploadTypes.h"
#include "Resources/Buffers/Buffer.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace {

#define SETUP(condition) do { if (!(condition)) { std::printf("SETUP FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); return 2; } } while (false)

using namespace org::services;

constexpr std::uint32_t kRows = 64;

// One batch of uploads into the pool's only backing.
class Uploads final : public org::runtime::IUploadService {
public:
    struct Queued {
        std::shared_ptr<org::TrackedUploadTicket> ticket;
        std::size_t offset = 0;
        std::vector<std::byte> bytes;
    };
    std::vector<Queued> queued;
    std::vector<std::byte> backing = std::vector<std::byte>(kRows * sizeof(std::uint32_t));

    // Runs what was not cancelled, last to first.
    void Submit() {
        for (auto upload = queued.rbegin(); upload != queued.rend(); ++upload) {
            auto expected = org::TrackedUploadTicketState::Queued;
            if (upload->ticket->state.compare_exchange_strong(expected, org::TrackedUploadTicketState::Completed))
                std::memcpy(backing.data() + upload->offset, upload->bytes.data(), upload->bytes.size());
        }
        queued.clear();
    }

    std::shared_ptr<org::TrackedUploadTicket> QueueTrackedStreamingUploadSegments(std::span<const org::StreamingUploadSegment> segments,
        size_t totalSize, org::WorkerOwnedDestination, size_t dstOffset) override {
        Queued upload;
        for (const auto& segment : segments) {
            const auto* data = reinterpret_cast<const std::byte*>(segment.data);
            upload.bytes.insert(upload.bytes.end(), data, data + segment.size);
        }
        if (upload.bytes.size() != totalSize || dstOffset + totalSize > backing.size()) return {};
        upload.ticket = std::make_shared<org::TrackedUploadTicket>();
        upload.offset = dstOffset;
        queued.push_back(std::move(upload));
        return queued.back().ticket;
    }

    void Initialize() override {}
    void SetUploadResolveContext(org::runtime::UploadResolveContext) override {}
    std::shared_ptr<org::RenderPass> GetUploadPass() const override { return {}; }
    void UploadData(const void*, size_t, org::runtime::UploadTarget, size_t, const char*, int) override {}
    void UploadTextureSubresources(org::runtime::UploadTarget, rhi::Format, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
        const rhi::helpers::SubresourceData*, uint32_t, const char*, int) override {}
    void QueueResourceCopy(const std::shared_ptr<org::Resource>&, const std::shared_ptr<org::Resource>&, size_t) override {}
    void ProcessDeferredReleases(uint32_t) override {}
    void Cleanup() override {}
};

struct Outcome {
    bool ok = false;
    std::size_t live = 0;     // uploads that were not cancelled when the batch went
    std::uint32_t first = 0;  // row 0 after it
};

// Rows of 1, with `emptied` a version without rows, then rows of 3.
Outcome Run(bool emptied) {
    Outcome outcome;
    Uploads uploads;
    BackingPoolHooks hooks;
    hooks.allocate = [](const BackingRequest&) {
        auto storage = std::shared_ptr<void>(::operator new(sizeof(org::Buffer)), [](void* block) { ::operator delete(block); });
        BackingAllocation allocation;
        allocation.buffer = std::shared_ptr<org::Buffer>(storage, static_cast<org::Buffer*>(storage.get()));
        allocation.address = 0x100000ull;
        allocation.srvIndex = 1;
        return allocation;
    };
    const auto pool = BackingPool::Create(std::move(hooks), std::make_shared<RetirementClock>(), { .name = "review8", .maxPerClass = 1, .framesInFlight = 3 });
    const Backing* backing = nullptr;
    const auto build = [&](std::uint64_t sequence, std::uint32_t rows, std::uint32_t value) {
        const std::vector<std::uint32_t> values(rows, value);
        VersionedBufferBuildInput input;
        input.uploadService = &uploads;
        input.debugName = "review8";
        input.writeSequence = sequence;
        input.elementStride = sizeof(std::uint32_t);
        input.elementCount = rows;
        input.capacity = kRows;
        input.backingPool = pool;
        input.image = BufferImage::FromBytes(std::as_bytes(std::span(values)));
        input.journalBaseSequence = sequence;  // no writes are kept: each version is a whole image
        VersionedBufferBuildContext context;
        context.revision = sequence;
        const auto built = BuildVersionedBuffer(input, context);
        if (built.kind != VersionedBufferBuildOutcome::Kind::Ready || !built.version) {
            std::printf("version %llu was not built: %s\n", static_cast<unsigned long long>(sequence), built.error.c_str());
            return false;
        }
        const auto* leased = built.version->lease.Get().get();
        const bool same = !backing || backing == leased;
        backing = leased;
        return same;  // the version goes here, before its upload was submitted
    };
    if (!build(1, kRows, 1) || (emptied && !build(2, 0, 0)) || !build(3, kRows, 3)) return outcome;
    for (const auto& upload : uploads.queued) outcome.live += upload.ticket->state.load() == org::TrackedUploadTicketState::Queued;
    uploads.Submit();
    std::memcpy(&outcome.first, uploads.backing.data(), sizeof(outcome.first));
    outcome.ok = true;
    return outcome;
}

} // namespace

int main() {
    const auto control = Run(false);
    SETUP(control.ok);
    if (control.live != 1 || control.first != 3) {
        std::printf("CONTROL FAILED: %zu uploads ran and row 0 is %u, expected one and 3\n", control.live, control.first);
        return 2;
    }
    std::puts("CONTROL ok");
    const auto outcome = Run(true);
    SETUP(outcome.ok);
    if (outcome.live == 1 && outcome.first == 3) {
        std::puts("PASS");
        return 0;
    }
    std::printf("BUG orghost-F7: expected only the third version's upload to run and row 0 to be 3, got %zu uploads and %u\n", outcome.live, outcome.first);
    return 1;
}
