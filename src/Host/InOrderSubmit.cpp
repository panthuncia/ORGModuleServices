#include <ORGModuleServices/Host/InOrderSubmit.h>

#include <OpenRenderGraph/Host/GraphHostClass.h>

#include <exception>
#include <format>
#include <utility>

namespace org::services::host {

bool SubmitInOrder(std::string_view label, std::span<const org::ExternalClient::Access> accesses,
                   const std::function<void(rhi::CommandList&)>& record, std::shared_ptr<const void> keepAlive,
                   std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits, const InOrderHooks& hooks) {
    const bool queues = hooks.queues ? hooks.queues() : [&] {
        const auto* host = hooks.hooks.Host();
        return host && host->SubmissionThreadOn() && hooks.hooks.IsRenderOwner();
    }();
    if (!queues)
        return hooks.submitNow(label, accesses, record, std::move(keepAlive), signals, waits);
    // Stages whose commit point this is commit first. Their epochs are queued ahead of this work.
    if (hooks.beforeGpuWork)
        hooks.beforeGpuWork();
    std::shared_ptr<org::ExternalClient::Recorded> recorded;
    std::function<void(org::ExternalClient&)> ahead;
    {
        std::lock_guard guard(*hooks.lock);
        if (hooks.shutDown && hooks.shutDown())
            return false;
        auto* client = hooks.client();
        if (!client)
            hooks.hooks.Fail(hooks.area, std::format("'{}' has no external client to submit through", label));
        // What is queued before this work goes ahead of it, as with submitNow.
        if (hooks.takeAhead)
            ahead = hooks.takeAhead();
        try {
            recorded = client->Record(0, accesses, record, signals, std::move(keepAlive), waits);
        } catch (const std::exception& e) {
            hooks.hooks.Fail(hooks.area, std::format("the external client could not record '{}': {}", label, e.what()));
        }
    }
    // Queued after the lock goes: a pass recorded on the submission thread may submit through this client meanwhile.
    auto submit = [&hooks, recorded = std::move(recorded), ahead = std::move(ahead), label = std::string(label)]() mutable {
        std::lock_guard guard(*hooks.lock);
        if (hooks.shutDown && hooks.shutDown())
            return;
        auto* client = hooks.client();
        try {
            if (ahead)
                ahead(*client);
            client->SubmitRecorded(std::move(recorded));
        } catch (const std::exception& e) {
            hooks.hooks.Fail(hooks.area, std::format("the external client could not submit '{}': {}", label, e.what()));
        }
        if (hooks.submitted)
            hooks.submitted();
    };
    if (hooks.enqueue)
        hooks.enqueue(std::move(submit));
    else if (auto* host = hooks.hooks.Host())
        host->EnqueueOnSubmitThread(std::move(submit));
    else
        submit();
    return true;
}

}  // namespace org::services::host
