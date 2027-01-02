#pragma once

#include <ORGModuleServices/Async/ArtifactPosts.h>
#include <ORGModuleServices/VersionedBufferBuild.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace org::services {

/** @brief A versioned buffer build's outcome on the done lane: the version once GPU ready, or null and why. */
using VersionedBufferDone = std::function<void(std::shared_ptr<const PublishedBufferVersion> version, std::string error)>;

/**
 * @brief One poster's versioned buffer builds on a graph whose producer for the kind is RegisterVersionedBufferProducer's,
 * without a wrap hook (the payload is the version).
 */
template <class Binding>
using VersionedBufferPosts = async::ArtifactPosts<Binding>;

/** @brief Posts a buffer's next version (ArtifactPosts::Post). False when the graph refused it: `done` does not run. The posting thread only. */
template <class Binding>
bool PostVersionedBuffer(async::StateGraph<Binding>& graph, async::ArtifactPosts<Binding>& posts, VersionedBufferBuildInput input, VersionedBufferDone done) {
    return posts.Post(graph, async::ArtifactPayload::Make(std::make_shared<const VersionedBufferBuildInput>(std::move(input))),
        [done = std::move(done)](const async::ArtifactPayload& payload, std::string error) {
            auto version = payload.Get<PublishedBufferVersion>();
            if (!version && error.empty()) error = "the build made no version";
            done(std::move(version), std::move(error));
        });
}

} // namespace org::services
