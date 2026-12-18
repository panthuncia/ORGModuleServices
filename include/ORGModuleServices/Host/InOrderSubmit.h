#pragma once

// Work outside the graphs, submitted in its place among the render owner's queued epochs.
//
// The render owner records the work now, on its own thread, and the submission thread admits and submits it after the epochs
// queued before it, so the owner never waits for them. Without a submission thread the work is submitted at once (submitNow).

#include <ORGModuleServices/Host/HostHooks.h>

#include <OpenRenderGraph/ExternalClient.h>
#include <rhi.h>

#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace org::services::host {

// The hooks of one client. The submission thread reads them after SubmitInOrder returns, so they outlive every submission.
struct InOrderHooks {
    /** @brief host (its submission thread), isRenderOwner and fatal. */
    HostHooks hooks;
    /** @brief Names the fatals. */
    std::string area = "external work";
    /** @brief Whether the caller queues its submissions on the submission thread. Empty: the host's thread is on and the caller owns rendering. */
    std::function<bool()> queues;
    /** @brief Runs a closure on the submission thread, after the epochs queued before it. Empty: GraphHost::EnqueueOnSubmitThread. */
    std::function<void(std::function<void()>)> enqueue;
    /** @brief When the caller does not queue: submits now, with SubmitInOrder's arguments. Required. */
    std::function<bool(std::string_view label, std::span<const org::ExternalClient::Access> accesses,
                       const std::function<void(rhi::CommandList&)>& record, std::shared_ptr<const void> keepAlive,
                       std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits)>
        submitNow;
    /** @brief Before recording, when the caller queues: work that must reach the GPU first gets ready (stages that commit here). Optional. */
    std::function<void()> beforeGpuWork;
    /** @brief Held around every use of the client, on both threads. Required. */
    std::mutex* lock = nullptr;
    /** @brief The client, read under lock. Null is fatal. Required. */
    std::function<org::ExternalClient*()> client;
    /** @brief Read under lock: nothing is submitted any more, and SubmitInOrder returns false. Optional. */
    std::function<bool()> shutDown;
    /**
     * @brief Under lock on the caller, before recording: takes what must reach the queue ahead of this work. What it returns runs
     * under lock on the submission thread, before the recorded work is submitted. Optional.
     */
    std::function<std::function<void(org::ExternalClient&)>()> takeAhead;
    /** @brief Under lock on the submission thread, after the work was submitted. Optional. */
    std::function<void()> submitted;
};

/**
 * @brief Records on the calling thread and submits on the submission thread, in order (see the file comment). record runs before
 * this returns. A failure to record or submit is fatal.
 * @return False only after shutDown.
 */
bool SubmitInOrder(std::string_view label, std::span<const org::ExternalClient::Access> accesses,
                   const std::function<void(rhi::CommandList&)>& record, std::shared_ptr<const void> keepAlive,
                   std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits, const InOrderHooks& hooks);

}  // namespace org::services::host
