#include <ORGModuleServices/Host/ExternalWork.h>

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/RenderGraph/PersistentGraph.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/StagedUploadBatch.h>

#include <exception>
#include <format>
#include <thread>
#include <utility>

namespace org::services::host {

void ExternalWork::Fail(std::string_view what, std::string_view label, const char* why) const {
    m_hooks.Fail(m_name, std::format("the external client could not {} '{}': {}", what, label, why));
}

void ExternalWork::Start(std::shared_ptr<org::Runtime> runtime, rhi::Device device) {
    std::lock_guard guard(m_lock);
    if (m_client || m_shutDown)
        m_hooks.Fail(m_name, "the external client was made twice, or after its shutdown");
    m_runtime = runtime;
    org::ExternalClient::Desc desc{};
    desc.runtime = std::move(runtime);
    // In the graphs' order, since a handoff matches queues by slot.
    for (const auto kind : {rhi::QueueKind::Graphics, rhi::QueueKind::Compute, rhi::QueueKind::Copy})
        desc.queues.push_back({device.GetQueue(kind), kind});
    desc.name = m_name;
    desc.entryFullBarrier = true;
    desc.capacity = 256;  // so that a submission never waits for a slot
    try {
        m_client = std::make_unique<org::ExternalClient>(std::move(desc));
    } catch (const std::exception& e) {
        Fail("start", m_name, e.what());
    }
}

ExternalWork::UploadBatches ExternalWork::TakeQueuedUploads() {
    UploadBatches batches;
    const auto& uploads = m_runtime->Uploads();
    if (!uploads || !uploads->TakeStagedUploadsForSubmission(batches))
        batches.clear();
    return batches;
}

void ExternalWork::SubmitUploads(UploadBatches batches) {
    if (batches.empty())
        return;
    // Held until the copies are submitted, so no graph's admission comes between the textures' states and their copies.
    std::unique_lock hold(m_runtime->Sequencer()->mutex);
    m_runtime->SeedFreshTextureUploads(batches, 0);
    auto keep = std::make_shared<const UploadBatches>(std::move(batches));
    m_client->Submit(
        0, {},
        [keep](rhi::CommandList& list) {
            org::runtime::StagedUploadBatch::RecordCopies(list, *keep, "external work uploads");
            const auto full = rhi::FullMemoryBarrier();
            list.Barriers({.globals = {&full, 1u}});
        },
        {}, keep, {});
}

bool ExternalWork::Submit(std::string_view label, std::span<const Access> accesses, const Record& record, std::shared_ptr<const void> keepAlive,
                          std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits) {
    for (;;) {
        {
            std::lock_guard guard(m_lock);
            if (m_shutDown)
                return false;
            if (!m_client)
                Fail("submit", label, "it was not started");
            try {
                SubmitUploads(TakeQueuedUploads());
                m_client->Submit(0, accesses, record, signals, keepAlive, waits);
                ++m_submissions;
                return true;
            } catch (const org::ExternalClient::ResourceMoving&) {
                // The host's owner thread is switching a resource to new memory, and nothing was recorded. It never throws this on
                // that thread itself.
            } catch (const std::exception& e) {
                Fail("submit", label, e.what());
            }
        }
        std::this_thread::yield();  // the switch does not take the lock and lasts a few calls
    }
}

bool ExternalWork::SubmitInOrder(org::GraphHost& host, std::string_view label, std::span<const Access> accesses, const Record& record,
                                 std::shared_ptr<const void> keepAlive, std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits) {
    std::shared_ptr<org::ExternalClient::Recorded> recorded;
    // Open until the work is submitted, so that what is released meanwhile waits for it.
    std::shared_ptr<org::Runtime::AssignmentScope> assigned;
    UploadBatches uploads;
    {
        std::lock_guard guard(m_lock);
        if (m_shutDown)
            return false;
        if (!m_client)
            Fail("record", label, "it was not started");
        assigned = std::make_shared<org::Runtime::AssignmentScope>(*m_runtime);
        uploads = TakeQueuedUploads();
        try {
            recorded = m_client->Record(0, accesses, record, signals, std::move(keepAlive), waits);
        } catch (const std::exception& e) {
            Fail("record", label, e.what());
        }
    }
    // Queued after the lock goes: a pass recorded on the submission thread may submit through this client meanwhile.
    host.EnqueueOnSubmitThread([this, recorded = std::move(recorded), uploads = std::move(uploads), assigned = std::move(assigned),
                                label = std::string(label)]() mutable {
        std::lock_guard guard(m_lock);
        if (m_shutDown)
            return;
        try {
            SubmitUploads(std::move(uploads));
            m_client->SubmitRecorded(std::move(recorded));
        } catch (const std::exception& e) {
            Fail("submit", label, e.what());
        }
        ++m_submissions;
        assigned->Close();
    });
    return true;
}

bool ExternalWork::Available() const {
    std::lock_guard guard(m_lock);
    return m_client && !m_shutDown;
}

void ExternalWork::Shutdown() {
    std::lock_guard guard(m_lock);
    m_shutDown = true;
    if (!m_client)
        return;
    try {
        m_client->ShutdownTaskWorkers();
        m_client.reset();  // waits for every submission
    } catch (const std::exception& e) {
        m_hooks.Log(LogLevel::Error, std::format("{}: shutdown failed: {}", m_name, e.what()));
        (void)m_client.release();
    }
    m_runtime.reset();
    m_hooks.Log(LogLevel::Info, std::format("{}: {} submissions in the session", m_name, m_submissions));
}

}  // namespace org::services::host
