#pragma once

// GPU work outside the graphs of a graph host, through an ORG ExternalClient of its own.
//
// Each submission lists the graph resources it uses, and its barriers come from the graphs' own ledgers. It starts with a full
// memory barrier, for work on untracked resources that the ledgers do not see. Uploads queued before it are copied ahead of it.
// It fails through HostHooks::Fail.

#include <ORGModuleServices/Host/HostHooks.h>

#include <OpenRenderGraph/ExternalClient.h>
#include <rhi.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace org {
class Runtime;
namespace runtime {
class StagedUploadBatch;
}
}

namespace org::services::host {

// Any thread. It outlives every submission.
class ExternalWork {
public:
    using Access = org::ExternalClient::Access;
    using Record = std::function<void(rhi::CommandList&)>;

    /** @brief hooks: fatal and log. name: the client's, and the fatals' area. */
    ExternalWork(HostHooks hooks, std::string name) : m_hooks(std::move(hooks)), m_name(std::move(name)) {}

    /** @brief Makes the client, once. */
    void Start(std::shared_ptr<org::Runtime> runtime, rhi::Device device);

    /**
     * @brief Submits now on the graphics queue, after waits. Does not wait for a host's submission thread: drain it first when the work
     * must follow what it holds. False only after Shutdown.
     */
    bool Submit(std::string_view label, std::span<const Access> accesses, const Record& record, std::shared_ptr<const void> keepAlive,
                std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits);

    /** @brief Records now, on the calling thread, and submits on host's submission thread, after the epochs queued before it. False only after Shutdown. */
    bool SubmitInOrder(org::GraphHost& host, std::string_view label, std::span<const Access> accesses, const Record& record,
                       std::shared_ptr<const void> keepAlive, std::span<const rhi::TimelinePoint> signals, std::span<const rhi::TimelinePoint> waits);

    /** @brief Between Start and Shutdown. */
    [[nodiscard]] bool Available() const;

    /** @brief Waits for the client's submissions and drops it. */
    void Shutdown();

private:
    using UploadBatches = std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>;

    // Both with the lock held.
    UploadBatches TakeQueuedUploads();
    void SubmitUploads(UploadBatches batches);
    [[noreturn]] void Fail(std::string_view what, std::string_view label, const char* why) const;

    const HostHooks m_hooks;
    const std::string m_name;
    mutable std::mutex m_lock;  // held around every use of the client
    std::shared_ptr<org::Runtime> m_runtime;
    std::unique_ptr<org::ExternalClient> m_client;
    bool m_shutDown = false;
    std::uint64_t m_submissions = 0;
};

}  // namespace org::services::host
