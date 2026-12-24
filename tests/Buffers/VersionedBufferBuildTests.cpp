// BuildVersionedBuffer through a recording upload service.
// Compiled against OpenRenderGraph's headers (nothing of it is linked): backings carry stand-in org::Buffer pointers that only the
// recording service sees, as keys of their CPU-side contents.
#include <chrono>
#include <ORGModuleServices/Async/VersionedBufferProducer.h>
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/BufferJournal.h>
#include <ORGModuleServices/VersionedBufferBuild.h>

#include "Render/Runtime/IUploadService.h"
#include "Resources/Buffers/Buffer.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace org::services;

namespace {

void Check(bool condition, const std::source_location location = std::source_location::current()) {
    if (condition) return;
    std::fprintf(stderr, "check failed at %s:%u\n", location.file_name(), static_cast<unsigned>(location.line()));
    std::fflush(stderr);
    std::abort();
}

// Records the worker-path uploads into per-resource byte images; tickets complete at once, or with `defer` when Flush submits what was
// queued (a cancelled ticket's writes never land).
class RecordingUploads final : public org::runtime::IUploadService {
public:
    struct Upload {
        const org::Resource* resource = nullptr;
        std::size_t offset = 0, size = 0;
    };
    std::map<const org::Resource*, std::vector<std::byte>> memory;
    std::vector<Upload> uploads;
    bool refuse = false;
    std::size_t acceptOnly = SIZE_MAX;  // this many more uploads are taken, then they are refused
    bool defer = false;
    std::vector<std::pair<std::shared_ptr<org::TrackedUploadTicket>, std::function<void()>>> queued;

    std::shared_ptr<org::TrackedUploadTicket> Land(std::function<void()> write) {
        auto ticket = std::make_shared<org::TrackedUploadTicket>();
        if (defer) {
            queued.emplace_back(ticket, std::move(write));
            return ticket;
        }
        write();
        ticket->state.store(org::TrackedUploadTicketState::Completed);
        return ticket;
    }
    void Flush() {
        for (auto& [ticket, write] : queued) {
            auto expected = org::TrackedUploadTicketState::Queued;
            if (ticket->state.compare_exchange_strong(expected, org::TrackedUploadTicketState::Completed)) write();
        }
        queued.clear();
    }

    std::shared_ptr<org::TrackedUploadTicket> QueueTrackedStreamingUploadSegments(std::span<const org::StreamingUploadSegment> segments,
        size_t totalSize, org::WorkerOwnedDestination destination, size_t dstOffset) override {
        if (refuse || acceptOnly == 0u) return {};
        if (acceptOnly != SIZE_MAX) --acceptOnly;
        Check(destination.ownership == org::WorkerOwnedDestination::Ownership::PooledBackingLease && destination.resource);
        // Staged when queued, as the service does: the segments are only valid during the call.
        std::vector<std::byte> staged;
        for (const auto& segment : segments) {
            const auto* data = reinterpret_cast<const std::byte*>(segment.data);
            staged.insert(staged.end(), data, data + segment.size);
        }
        Check(staged.size() == totalSize);
        uploads.push_back({destination.resource.get(), dstOffset, totalSize});
        return Land([this, resource = destination.resource.get(), dstOffset, staged = std::move(staged)] {
            auto& bytes = memory[resource];
            if (bytes.size() < dstOffset + staged.size()) bytes.resize(dstOffset + staged.size());
            std::memcpy(bytes.data() + dstOffset, staged.data(), staged.size());
        });
    }
    std::size_t UploadedBytes() const {
        std::size_t total = 0;
        for (const auto& upload : uploads) total += upload.size;
        return total;
    }

    // GPU copies between the recorded images, applied in queue order (as the worker path orders them after earlier uploads).
    struct Copy {
        const org::Resource* source = nullptr;
        const org::Resource* destination = nullptr;
        std::size_t srcOffset = 0, dstOffset = 0, size = 0;
    };
    std::vector<Copy> copies;
    std::size_t copyCalls = 0;
    bool cannotCopy = false;

    std::shared_ptr<org::TrackedUploadTicket> QueueTrackedStreamingCopyRanges(std::shared_ptr<org::Resource> source,
        std::span<const org::StreamingCopyRange> ranges, org::WorkerOwnedDestination destination) override {
        if (cannotCopy) return {};
        Check(destination.ownership == org::WorkerOwnedDestination::Ownership::PooledBackingLease && destination.resource && source);
        Check(source.get() != destination.resource.get());
        ++copyCalls;
        for (const auto& range : ranges) {
            Check(range.size != 0u);
            copies.push_back({source.get(), destination.resource.get(), range.srcOffset, range.dstOffset, range.size});
        }
        return Land([this, source = source.get(), resource = destination.resource.get(),
                        ranges = std::vector<org::StreamingCopyRange>(ranges.begin(), ranges.end())] {
            const auto& from = memory.at(source);
            auto& to = memory[resource];
            for (const auto& range : ranges) {
                Check(from.size() >= range.srcOffset + range.size);
                if (to.size() < range.dstOffset + range.size) to.resize(range.dstOffset + range.size);
                std::memcpy(to.data() + range.dstOffset, from.data() + range.srcOffset, range.size);
            }
        });
    }
    std::size_t CopiedBytes() const {
        std::size_t total = 0;
        for (const auto& copy : copies) total += copy.size;
        return total;
    }
    void Clear() {
        uploads.clear();
        copies.clear();
        copyCalls = 0;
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

const org::Resource* KeyOf(const std::shared_ptr<org::Buffer>& buffer) { return std::shared_ptr<org::Resource>(buffer).get(); }

// A pool whose backings carry stand-in buffer pointers (never dereferenced; distinct per backing) and distinct device addresses.
std::shared_ptr<BackingPool> MakePool(std::shared_ptr<RetirementClock> clock, std::uint32_t maxPerClass = 0, std::uint32_t spareFree = 4) {
    BackingPoolHooks hooks;
    auto next = std::make_shared<std::uint64_t>(0);
    hooks.allocate = [next](const BackingRequest& request) {
        const auto index = ++*next;
        auto storage = std::shared_ptr<void>(::operator new(sizeof(org::Buffer)), [](void* block) { ::operator delete(block); });
        BackingAllocation allocation;
        allocation.buffer = std::shared_ptr<org::Buffer>(storage, static_cast<org::Buffer*>(storage.get()));
        allocation.address = 0x100000ull * index;
        allocation.srvIndex = static_cast<std::uint32_t>(index);
        (void)request;
        return allocation;
    };
    return BackingPool::Create(std::move(hooks), std::move(clock), {.name = "build", .maxPerClass = maxPerClass, .framesInFlight = 3, .spareFree = spareFree});
}

VersionedBufferBuildContext Context(std::uint64_t revision) {
    VersionedBufferBuildContext context;
    context.revision = revision;
    return context;
}

// The backing's recorded contents equal `expected` (over its length).
void CheckContents(const RecordingUploads& uploads, const BackingLease& lease, std::span<const std::byte> expected) {
    const auto found = uploads.memory.find(KeyOf(lease->buffer));
    Check(found != uploads.memory.end() && found->second.size() >= expected.size());
    Check(std::memcmp(found->second.data(), expected.data(), expected.size()) == 0);
}

// The leased backing GPU-copies what it lacks of the predecessor (changedSince its contentEpoch, or the
// predecessor whole), less the delta, which is uploaded once.
void TestPredecessorCopy() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    constexpr std::uint32_t kRows = 64;
    constexpr std::uint32_t kRow = sizeof(std::uint32_t);

    // The host: its rows, a log of (sequence, row) writes, and the rows written since the last version (the next delta).
    std::vector<std::uint32_t> rows;
    std::vector<std::pair<std::uint64_t, std::size_t>> log;
    std::vector<std::size_t> pending;
    std::uint64_t next = 1;
    std::uint64_t capacity = kRows;
    bool journalReaches = true;
    const auto set = [&](std::size_t row, std::uint32_t value) {
        if (row >= rows.size()) rows.resize(row + 1);
        rows[row] = value;
        log.emplace_back(next, row);
        pending.push_back(row);
    };
    const auto build = [&](std::shared_ptr<const PublishedBufferVersion> previous, std::shared_ptr<const void> keep = {}) {
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.debugName = "copy";
        input.writeSequence = next;
        input.elementStride = kRow;
        input.elementCount = rows.size();
        input.capacity = capacity;
        input.backingPool = pool;
        const std::uint64_t through = previous ? previous->writeSequence : 0u;
        input.previous = std::move(previous);
        input.changedSince = [&, through](std::uint64_t from) -> std::optional<std::vector<BufferByteRange>> {
            if (!journalReaches) return std::nullopt;
            std::vector<BufferByteRange> ranges;
            for (const auto& [sequence, row] : log)
                if (sequence > from && sequence <= through) ranges.push_back({row * kRow, kRow});
            return ranges;
        };
        input.emitDelta = [&](const auto& write) {
            for (const auto row : pending) write(&rows[row], kRow, row * kRow);
        };
        input.keep = std::move(keep);
        uploads->Clear();
        auto outcome = BuildVersionedBuffer(input, Context(next));
        if (outcome.kind == VersionedBufferBuildOutcome::Kind::Ready) {
            ++next;
            pending.clear();
        }
        return outcome;
    };
    const auto take = [](VersionedBufferBuildOutcome& outcome) {
        Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Ready && outcome.version);
        return std::shared_ptr<const PublishedBufferVersion>(std::move(outcome.version));
    };
    const auto contents = [&] { return std::as_bytes(std::span(rows)); };

    // v1, no predecessor: the delta is the whole version, uploaded alone.
    for (std::uint32_t row = 0; row < kRows; ++row) set(row, row);
    auto outcome = build(nullptr);
    auto v1 = take(outcome);
    Check(uploads->copyCalls == 0 && uploads->UploadedBytes() == kRows * kRow);
    Check(v1->writeSequence == 1 && v1->lease->contentEpoch.load() == 1);
    CheckContents(*uploads, v1->lease, contents());
    const auto* backingA = v1->lease.Get().get();

    // v2 while v1 holds A: a fresh backing B, so v1 is copied whole less the delta (row 5), which is uploaded once.
    set(5, 500);
    outcome = build(v1);
    auto v2 = take(outcome);
    const auto* backingB = v2->lease.Get().get();
    Check(backingB != backingA && v2->revisionMode == BufferRevisionMode::Patch && v2->lease->contentEpoch.load() == 2);
    Check(uploads->copyCalls == 1 && uploads->copies.size() == 2 && uploads->CopiedBytes() == (kRows - 1) * kRow);
    Check(uploads->copies[0].source == KeyOf(v1->resource) && uploads->copies[0].dstOffset == 0 && uploads->copies[0].size == 5 * kRow);
    Check(uploads->uploads.size() == 1 && uploads->uploads[0].offset == 5 * kRow && uploads->UploadedBytes() == kRow);
    CheckContents(*uploads, v2->lease, contents());

    // v3 while v1 and v2 hold theirs: another fresh backing C, v2 whole less rows 9..11.
    set(9, 900);
    set(10, 1000);
    set(11, 1100);
    outcome = build(v2);
    auto v3 = take(outcome);
    Check(v3->lease.Get().get() != backingA && v3->lease.Get().get() != backingB);
    Check(uploads->CopiedBytes() == (kRows - 3) * kRow && uploads->UploadedBytes() == 3 * kRow);
    CheckContents(*uploads, v3->lease, contents());

    // v4: v1 goes, so A (epoch 1, two versions behind v3) is reused. It copies only changedSince(1) - row 5 and rows 9..11 - less
    // the delta (row 10, and row 20 written twice), and the delta is uploaded once.
    v1.reset();
    set(10, 1001);
    set(20, 2000);
    set(20, 2001);
    outcome = build(v3);
    auto v4 = take(outcome);
    Check(v4->lease.Get().get() == backingA && v4->lease->contentEpoch.load() == 4);
    Check(uploads->copyCalls == 1 && uploads->copies.size() == 3 && uploads->CopiedBytes() == 3 * kRow);
    Check(uploads->copies[0].dstOffset == 5 * kRow && uploads->copies[1].dstOffset == 9 * kRow && uploads->copies[2].dstOffset == 11 * kRow);
    Check(uploads->copies[0].source == KeyOf(v3->resource) && uploads->copies[0].srcOffset == 5 * kRow);
    Check(uploads->uploads.size() == 2 && uploads->UploadedBytes() == 2 * kRow);
    CheckContents(*uploads, v4->lease, contents());

    // v5: v2 goes and B (epoch 2) is reused, but the journal no longer reaches back (changedSince is nullopt): v4 whole less row 30.
    v2.reset();
    journalReaches = false;
    set(30, 3000);
    outcome = build(v4);
    auto v5 = take(outcome);
    Check(v5->lease.Get().get() == backingB && v5->lease->contentEpoch.load() == 5);
    Check(uploads->CopiedBytes() == (kRows - 1) * kRow && uploads->UploadedBytes() == kRow);
    CheckContents(*uploads, v5->lease, contents());
    journalReaches = true;

    // v6, growth to 80 rows: a Replace into a bigger class copies v5's used bytes whole, less the delta (row 0 and the 16 new rows).
    capacity = 128;
    set(0, 7);
    for (std::uint32_t row = kRows; row < kRows + 16; ++row) set(row, 10000 + row);
    outcome = build(v5);
    auto v6 = take(outcome);
    Check(v6->revisionMode == BufferRevisionMode::Replace && v6->capacity == 128 && v6->elementCount == kRows + 16);
    Check(uploads->copies.size() == 1 && uploads->copies[0].dstOffset == kRow && uploads->CopiedBytes() == (kRows - 1) * kRow);
    Check(uploads->UploadedBytes() == 17 * kRow);
    CheckContents(*uploads, v6->lease, contents());

    // The ready token holds the predecessor (the copy's source) and the input's keep until it goes.
    auto keep = std::make_shared<int>(1);
    const std::weak_ptr<int> kept = keep;
    const std::weak_ptr<const PublishedBufferVersion> predecessor = v6;
    set(1, 11);
    outcome = build(v6, std::move(keep));
    auto v7 = take(outcome);
    v6.reset();
    Check(outcome.ready && outcome.ready->Complete() && !kept.expired() && !predecessor.expired());
    CheckContents(*uploads, v7->lease, contents());
    outcome.ready.reset();
    Check(kept.expired() && predecessor.expired());

    // An upload service that cannot copy: v6's freed backing (epoch 6) would catch up with a copy, so the build fails, nothing is
    // uploaded, and the backing holds nothing a successor may catch up from.
    uploads->cannotCopy = true;
    set(2, 22);
    outcome = build(v7);
    Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Failed && !outcome.error.empty() && uploads->uploads.empty());
    std::uint64_t holdingSix = 0;
    pool->Visit([&](const Backing& backing) { holdingSix += backing.contentEpoch.load() == 6; });
    Check(holdingSix == 0);
    uploads->cannotCopy = false;

    // Without a predecessor the delta must cover the version.
    rows.assign(4, 1);
    pending = {0};
    capacity = 4;
    outcome = build(nullptr);
    Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Failed && uploads->uploads.empty());
}

// A version whose uploads were cancelled, or were still queued when its backing was leased again, leaves a backing that holds nothing: a
// later version built into it from the journal has every row.
void TestCancelledUploads() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    std::vector<std::uint32_t> rows(64);
    for (std::uint32_t row = 0; row < rows.size(); ++row) rows[row] = row;
    const auto contents = [&] { return std::as_bytes(std::span(rows)); };
    BufferJournal journal(sizeof(std::uint32_t));
    journal.SetBackingPool(pool);
    journal.Initialize(contents(), rows.size(), rows.size());
    const auto set = [&](std::size_t row, std::uint32_t value) {
        rows[row] = value;
        journal.AppendWrite(row, std::as_bytes(std::span(&rows[row], 1)), rows.size());
    };
    std::uint64_t revision = 0;
    const auto build = [&] {
        auto capture = journal.CaptureDesired();
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.debugName = "cancelled";
        input.writeSequence = capture.writeSequence;
        input.elementStride = sizeof(std::uint32_t);
        input.elementCount = capture.elementCount;
        input.capacity = capture.capacity;
        input.previous = std::move(capture.previous);
        input.backingPool = pool;
        input.writes = std::move(capture.writes);
        input.image = std::move(capture.image);
        input.journalBaseSequence = capture.journalBaseSequence;
        uploads->Clear();
        auto outcome = BuildVersionedBuffer(input, Context(++revision));
        Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Ready && outcome.version && outcome.ready);
        return outcome;
    };

    // Two published versions, then the first one's backing A is free, two rows behind.
    auto first = build();
    const auto* backingA = first.version->lease.Get().get();
    journal.Acknowledge(first.version);
    set(5, 500);
    auto second = build();
    Check(second.version->lease.Get().get() != backingA);
    journal.Acknowledge(second.version);
    first = {};

    // A catches up for the next version, whose uploads are cancelled.
    uploads->defer = true;
    set(9, 900);
    auto cancelled = build();
    Check(cancelled.version->lease.Get().get() == backingA && uploads->UploadedBytes() < contents().size());
    Check(cancelled.ready->Cancel() && cancelled.ready->Failed());
    cancelled = {};

    // The next one is dropped with its uploads queued: they are cancelled when A is leased again.
    set(20, 2000);
    auto dropped = build();
    Check(dropped.version->lease.Get().get() == backingA && uploads->UploadedBytes() == contents().size());
    const auto droppedReady = dropped.ready;
    dropped = {};
    set(30, 3000);
    auto last = build();
    Check(last.version->lease.Get().get() == backingA && droppedReady->Failed());
    uploads->Flush();
    Check(last.ready->Complete());
    CheckContents(*uploads, last.version->lease, contents());

    // Submitted uploads still count: the next version into A sends only what it lacks.
    journal.Acknowledge(last.version);
    second = {};
    set(40, 4000);
    auto other = build();
    uploads->Flush();
    journal.Acknowledge(other.version);
    last = {};
    set(41, 4100);
    auto caughtUp = build();
    uploads->Flush();
    Check(caughtUp.version->lease.Get().get() == backingA && uploads->UploadedBytes() < contents().size());
    CheckContents(*uploads, caughtUp.version->lease, contents());
}

// A build that fails after some of its uploads were queued cancels those: its backing is free for another version, which they must
// not write into.
void TestFailedBuildCancelsItsUploads() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    std::vector<std::uint32_t> rows(256);
    for (std::uint32_t row = 0; row < rows.size(); ++row) rows[row] = row;
    BufferJournal journal(sizeof(std::uint32_t));
    journal.SetBackingPool(pool);
    journal.Initialize(std::as_bytes(std::span(rows)), rows.size(), rows.size());
    std::uint64_t revision = 0;
    const auto build = [&] {
        auto capture = journal.CaptureDesired();
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.debugName = "failed";
        input.writeSequence = capture.writeSequence;
        input.elementStride = sizeof(std::uint32_t);
        input.elementCount = capture.elementCount;
        input.capacity = capture.capacity;
        input.previous = std::move(capture.previous);
        input.backingPool = pool;
        input.writes = std::move(capture.writes);
        input.image = std::move(capture.image);
        input.journalBaseSequence = capture.journalBaseSequence;
        return BuildVersionedBuffer(input, Context(++revision));
    };
    const auto set = [&](std::size_t row, std::uint32_t value) {
        rows[row] = value;
        journal.AppendWrite(row, std::as_bytes(std::span(&rows[row], 1)), rows.size());
    };
    auto first = build();
    journal.Acknowledge(first.version);
    set(1, 100);
    auto second = build();
    journal.Acknowledge(second.version);
    first = {};

    // Rows this far apart are two uploads, of which the second is refused.
    set(200, 6000);
    uploads->defer = true;
    uploads->acceptOnly = 1;
    Check(build().kind == VersionedBufferBuildOutcome::Kind::Failed);
    Check(uploads->queued.size() == 1u && uploads->queued.front().first->state.load() == org::TrackedUploadTicketState::Cancelled);

    uploads->acceptOnly = SIZE_MAX;
    set(1, 101);
    auto last = build();
    Check(last.kind == VersionedBufferBuildOutcome::Kind::Ready);
    uploads->Flush();
    CheckContents(*uploads, last.version->lease, std::as_bytes(std::span(rows)));
}

// The same with the predecessor copy, and a predecessor whose own uploads were cancelled cannot be copied from.
void TestCancelledPredecessorCopy() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    std::vector<std::uint32_t> rows(16, 1);
    std::uint64_t next = 0;
    const auto build = [&](std::shared_ptr<const PublishedBufferVersion> previous, std::optional<std::size_t> row) {
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.writeSequence = ++next;
        input.elementStride = sizeof(std::uint32_t);
        input.elementCount = rows.size();
        input.capacity = rows.size();
        input.backingPool = pool;
        input.previous = std::move(previous);
        input.changedSince = [](std::uint64_t) { return std::optional<std::vector<BufferByteRange>>(std::in_place); };
        input.emitDelta = [&, row](const auto& write) {
            if (row)
                write(&rows[*row], sizeof(std::uint32_t), *row * sizeof(std::uint32_t));
            else
                write(rows.data(), rows.size() * sizeof(std::uint32_t), 0);
        };
        uploads->Clear();
        return BuildVersionedBuffer(input, Context(next));
    };
    auto first = build(nullptr, std::nullopt);
    Check(first.kind == VersionedBufferBuildOutcome::Kind::Ready);
    uploads->defer = true;
    rows[3] = 30;
    auto cancelled = build(first.version, 3);
    Check(cancelled.kind == VersionedBufferBuildOutcome::Kind::Ready && cancelled.ready->Cancel());
    const auto* backing = cancelled.version->lease.Get().get();
    Check(build(cancelled.version, 3).kind == VersionedBufferBuildOutcome::Kind::Failed);

    // A good version while the cancelled one still leases its backing, then one into that backing: changedSince would say it lacks
    // nothing, but it is copied whole.
    auto third = build(first.version, 3);
    Check(third.kind == VersionedBufferBuildOutcome::Kind::Ready);
    uploads->Flush();
    cancelled = {};
    rows[7] = 70;
    auto last = build(third.version, 7);
    Check(last.kind == VersionedBufferBuildOutcome::Kind::Ready && last.version->copiedWhole && last.version->lease.Get().get() == backing);
    uploads->Flush();
    CheckContents(*uploads, last.version->lease, std::as_bytes(std::span(rows)));
}

// BufferJournal::Commit: a small change to a large image uploads its blocks only, however the change is given; every version has
// exactly the contents its commit left, through growth, shrinking, regrowth, skipped versions and cancelled uploads.
void TestCommits() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    constexpr std::size_t kStride = 12;
    BufferJournal journal(kStride);
    journal.SetHistoryLimit(16);
    journal.SetBackingPool(pool);
    std::vector<std::byte> model;
    std::uint64_t revision = 0;
    const auto build = [&] {
        auto capture = journal.CaptureDesired();
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.debugName = "commit";
        input.writeSequence = capture.writeSequence;
        input.elementStride = kStride;
        input.elementCount = capture.elementCount;
        input.capacity = capture.capacity;
        input.previous = std::move(capture.previous);
        input.backingPool = pool;
        input.writes = std::move(capture.writes);
        input.image = std::move(capture.image);
        input.journalBaseSequence = capture.journalBaseSequence;
        uploads->Clear();
        auto outcome = BuildVersionedBuffer(input, Context(++revision));
        Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Ready && outcome.version);
        return outcome;
    };

    // 20000 rows: more than three pages.
    model.assign(20000 * kStride, std::byte{1});
    const auto whole = [&] { return BufferJournal::ByteWrite{0, model}; };
    const auto commitWhole = [&](bool skipUnchanged = false) {
        const std::array writes{whole()};
        return journal.Commit(writes, 20000, 20000, skipUnchanged);
    };
    Check(commitWhole() == 1);
    Check(commitWhole(true) == 1);
    Check(commitWhole() == 2);
    auto first = build();
    journal.Acknowledge(first.version);
    Check(commitWhole() == 3);  // a later sequence: the journal lets go of a version only for a newer one
    auto second = build();
    Check(second.version->lease.Get() != first.version->lease.Get());
    journal.Acknowledge(second.version);
    const auto* freed = first.version->lease.Get().get();
    first = {};  // its backing is free, and lacks what follows
    // One word, inside a row and given as a whole image, then a write across a page's end.
    model[7 * kStride + 4] = std::byte{9};
    Check(commitWhole(true) == 4);
    const std::vector<std::byte> across(8, std::byte{5});
    std::copy(across.begin(), across.end(), model.begin() + 65532);
    const std::array acrossPages{BufferJournal::ByteWrite{65532, across}};
    Check(journal.Commit(acrossPages, 20000, 20000, true) == 5);
    auto third = build();
    Check(third.version->lease.Get().get() == freed && uploads->UploadedBytes() <= 1024);
    CheckContents(*uploads, third.version->lease, model);
    bool threw = false;
    try {
        journal.Commit(acrossPages, 1, 1);
    } catch (const std::out_of_range&) {
        threw = true;
    }
    Check(threw && journal.DesiredSequence() == 5);
    second = {};
    third = {};

    // Random commits. Up to three versions are held; some are built and dropped, some have their uploads cancelled.
    std::uint32_t seed = 1;
    const auto random = [&](std::uint32_t below) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % below;
    };
    std::vector<VersionedBufferBuildOutcome> held;
    std::size_t uploaded = 0, total = 0;
    for (int step = 0; step < 3000; ++step) {
        std::size_t rows = model.size() / kStride;
        if (random(64) == 0) rows = 1 + random(12000);
        model.resize(rows * kStride);
        std::vector<std::vector<std::byte>> bytes;
        std::vector<BufferJournal::ByteWrite> writes;
        for (std::uint32_t count = random(4); count != 0; --count) {
            const auto offset = random(static_cast<std::uint32_t>(model.size()));
            const auto size = (std::min<std::size_t>)(1 + random(random(4) == 0 ? 3000 : 40), model.size() - offset);
            bytes.emplace_back(size, static_cast<std::byte>(random(256)));
            std::copy(bytes.back().begin(), bytes.back().end(), model.begin() + offset);
            writes.push_back({offset, bytes.back()});
        }
        if (random(2) == 0) writes.assign(1, whole());
        journal.Commit(writes, rows, rows, random(2) == 0);
        if (random(4) == 0) continue;  // never built
        uploads->defer = random(6) == 0;
        auto outcome = build();
        if (uploads->defer) {
            uploads->defer = false;
            const bool cancelled = random(2) == 0 && outcome.ready && outcome.ready->Cancel();
            if (!cancelled && random(2) == 0) continue;  // dropped with its uploads queued
            uploads->Flush();
            if (cancelled) continue;
        }
        CheckContents(*uploads, outcome.version->lease, model);
        uploaded += uploads->UploadedBytes();
        total += model.size();
        if (random(3) == 0) continue;  // built, never published
        journal.Acknowledge(outcome.version);
        held.push_back(std::move(outcome));
        if (held.size() > 3) held.erase(held.begin());
        // Held versions stay as their commits left them.
        for (const auto& version : held) {
            const auto image = version.version->MaterializeCpuImage();
            CheckContents(*uploads, version.version->lease, *image);
        }
    }
    Check(uploaded < total / 4 * 3);
}

void TestExhaustionSuspends() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock, 1);
    auto uploads = std::make_shared<RecordingUploads>();
    const std::vector<std::uint32_t> rows{1, 2, 3, 4};
    VersionedBufferBuildInput input;
    input.uploadOwner = uploads;
    input.uploadService = uploads.get();
    input.writeSequence = 1;
    input.elementStride = 4;
    input.elementCount = 4;
    input.capacity = 4;
    input.emitDelta = [&](const auto& write) { write(rows.data(), rows.size() * sizeof(std::uint32_t), 0); };
    input.backingPool = pool;
    auto first = BuildVersionedBuffer(input, Context(1));
    Check(first.kind == VersionedBufferBuildOutcome::Kind::Ready);

    std::uint64_t notified = 0;
    auto context = Context(2);
    context.allocateSuspension = [] { return std::uint64_t{42}; };
    context.notifySuspension = [&](std::uint64_t identity) { notified = identity; };
    input.writeSequence = 2;
    auto second = BuildVersionedBuffer(input, context);
    Check(second.kind == VersionedBufferBuildOutcome::Kind::Suspended && second.suspension == 42 && notified == 0);
    first.version.reset();  // its lease returns: the pool's availability wakes the graph
    Check(notified == 42);
    auto retried = BuildVersionedBuffer(input, context);
    Check(retried.kind == VersionedBufferBuildOutcome::Kind::Ready);
}

} // namespace

// Input::shrink: a chain whose capacity stayed at most the policy's share of its class for the window is made a Replace at the fresh
// class for the window's peak; the predecessor's copy is clipped to the smaller version's used bytes.
void TestPredecessorShrink() {
    auto clock = std::make_shared<RetirementClock>();
    auto pool = MakePool(clock);
    auto uploads = std::make_shared<RecordingUploads>();
    constexpr std::uint32_t kRow = sizeof(std::uint32_t);
    std::vector<std::uint32_t> rows;
    std::vector<std::size_t> pending;
    std::uint64_t next = 1;
    const auto build = [&](std::shared_ptr<const PublishedBufferVersion> previous) {
        VersionedBufferBuildInput input;
        input.uploadOwner = uploads;
        input.uploadService = uploads.get();
        input.debugName = "shrink";
        input.writeSequence = next;
        input.elementStride = kRow;
        input.elementCount = rows.size();
        input.capacity = (std::max<std::uint64_t>)(rows.size(), 1);
        input.backingPool = pool;
        input.shrink = org::services::ShrinkPolicy::WhenBelow(25, std::chrono::milliseconds(0), 2);
        input.previous = std::move(previous);
        input.changedSince = [](std::uint64_t) -> std::optional<std::vector<BufferByteRange>> { return std::nullopt; };
        input.emitDelta = [&](const auto& write) {
            for (const auto row : pending) write(&rows[row], kRow, row * kRow);
        };
        uploads->Clear();
        auto outcome = BuildVersionedBuffer(input, Context(next));
        Check(outcome.kind == VersionedBufferBuildOutcome::Kind::Ready && outcome.version);
        ++next;
        pending.clear();
        return std::shared_ptr<const PublishedBufferVersion>(std::move(outcome.version));
    };
    const auto contents = [&] { return std::as_bytes(std::span(rows)); };

    // v1: 256 rows, class 256 (a power of two).
    for (std::uint32_t row = 0; row < 256; ++row) {
        rows.push_back(row);
        pending.push_back(row);
    }
    auto v1 = build(nullptr);
    Check(v1->capacity == 256 && v1->shrinkWindow.seen == 0);

    // v2: the scene falls to 20 rows (row 3 changed): the first low ask opens the window, still a Patch at 256.
    rows.resize(20);
    rows[3] = 333;
    pending = {3};
    auto v2 = build(v1);
    Check(v2->revisionMode == BufferRevisionMode::Patch && v2->capacity == 256 && v2->shrinkWindow.seen == 1 && !v2->shrunk);
    Check(uploads->CopiedBytes() + uploads->UploadedBytes() == 20 * kRow);
    CheckContents(*uploads, v2->lease, contents());

    // v3: the window's second low ask: a Replace at the fresh class for the peak (32), v2 copied whole up to the 20 rows it holds.
    rows[7] = 777;
    pending = {7};
    auto v3 = build(v2);
    Check(v3->revisionMode == BufferRevisionMode::Replace && v3->capacity == 32 && v3->shrunk && v3->shrinkWindow.seen == 0);
    Check(uploads->CopiedBytes() == 19 * kRow && uploads->UploadedBytes() == kRow && v3->copiedWhole);
    for (const auto& copy : uploads->copies) Check(copy.dstOffset + copy.size <= 20 * kRow);
    CheckContents(*uploads, v3->lease, contents());

    // v4, v5: 20 of 32 is not low: Patches at 32, the window stays closed.
    auto v4 = build(v3);
    auto v5 = build(v4);
    Check(v5->revisionMode == BufferRevisionMode::Patch && v5->capacity == 32 && v5->shrinkWindow.seen == 0);

    // v6: growth past the class again: a Replace grown from 32, the window reset.
    for (std::uint32_t row = 20; row < 40; ++row) {
        rows.push_back(row);
        pending.push_back(row);
    }
    auto v6 = build(v5);
    Check(v6->revisionMode == BufferRevisionMode::Replace && v6->capacity >= 40 && !v6->shrunk);
    CheckContents(*uploads, v6->lease, contents());
}

int main() {
    TestPredecessorCopy();
    TestPredecessorShrink();
    TestCancelledUploads();
    TestFailedBuildCancelsItsUploads();
    TestCancelledPredecessorCopy();
    TestCommits();
    TestExhaustionSuspends();
    std::puts("ORGBufferBuildTests: all passed");
    return 0;
}
