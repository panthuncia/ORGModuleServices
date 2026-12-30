#pragma once

#include <ORGModuleServices/Async/ArtifactPosts.h>
#include <ORGModuleServices/Async/StateGraph.h>

#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace org::async {

/**
 * @brief A growth as graph work (the SARP/BasicRenderer model, BuildVersionedGpuBuffer): an artifact of the host's version kind
 * whose producer makes the versions and queues their fills on the dedicated uploader (VersionedBufferGrowth's GrowVersions), and
 * is ready once those copies completed (the uploader's tickets notify); `done` then runs on the poster's lane. Type-erased, so the
 * graph's library need not see ORG's buffers.
 */
struct VersionGrowthWork {
    struct Produced {
        std::shared_ptr<const void> value;           // what `done` is given
        std::shared_ptr<const GpuSubmissionSet> ready;  // null: ready now
        std::string error;  // set when a version could not be made or filled; `done` gets it
    };
    std::function<Produced()> produce;  // the producer's lane; a failure is returned in Produced::error
    std::function<void(std::shared_ptr<const void> value, std::string error)> done;  // the done lane, once: null and why on failure
};

/**
 * @brief Registers the producer of `kind`: a growth's work on (lane, domain), ready with its uploads' completion (the graph waits
 * for it, nothing else does). The host's hooks keep `kind` exact (allowCoalescing false): each growth is its own address.
 */
template <class Binding>
void RegisterVersionGrowthProducer(StateGraph<Binding>& graph, typename Binding::ArtifactKind kind, typename Binding::TaskLane lane,
    typename Binding::TaskDomain domain, std::string taskName) {
    using Graph = StateGraph<Binding>;
    typename Graph::ArtifactProducerRegistration registration;
    registration.lane = lane;
    registration.domain = domain;
    registration.taskName = std::move(taskName);
    registration.producer = [](const typename Graph::ArtifactBuildContext& context) {
        using Result = typename Graph::ArtifactBuildResult;
        const auto work = context.input.template Get<VersionGrowthWork>();
        if (!work || !work->produce) return Result::Failure("a growth without its work");
        try {
            auto produced = work->produce();
            if (!produced.error.empty()) return Result::Failure(std::move(produced.error));
            if (!produced.value) return Result::Failure("a growth produced nothing");
            auto ready = produced.ready;
            return Result::Ready(ArtifactPayload::Make(std::make_shared<const VersionGrowthWork::Produced>(std::move(produced))), std::move(ready));
        } catch (const std::exception& error) {
            return Result::Failure(error.what());
        }
    };
    graph.RegisterProducer(kind, std::move(registration));
}

/** @brief One poster's growths on a graph. */
template <class Binding>
using VersionGrowthPosts = ArtifactPosts<Binding>;

/** @brief Posts a growth (ArtifactPosts::Post). False when the graph refused it: `done` does not run. The posting thread only. */
template <class Binding>
bool PostVersionGrowth(StateGraph<Binding>& graph, ArtifactPosts<Binding>& posts, VersionGrowthWork work) {
    auto done = std::move(work.done);
    return posts.Post(graph, ArtifactPayload::Make(std::make_shared<const VersionGrowthWork>(std::move(work))),
        [done = std::move(done)](const ArtifactPayload& payload, std::string error) {
            const auto produced = payload.Get<VersionGrowthWork::Produced>();
            if (!produced && error.empty()) error = "no version";
            done(produced ? produced->value : nullptr, std::move(error));
        });
}

} // namespace org::async
