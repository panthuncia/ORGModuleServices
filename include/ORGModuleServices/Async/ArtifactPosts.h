#pragma once

#include <ORGModuleServices/Async/StateGraph.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace org::async {

/**
 * @brief One poster's requests of a kind whose artifacts are each made once, at an address of their own: the address ids it hands
 * out and the waits it keeps. One thread posts; it drops the waits that finished at its next post. The host's hooks keep `kind`
 * exact (allowCoalescing false).
 */
template <class Binding>
class ArtifactPosts {
public:
    using Graph = StateGraph<Binding>;
    /** @brief The done lane, once: the payload once GPU ready, or an empty one and why. */
    using Done = std::function<void(const ArtifactPayload& payload, std::string error)>;

    ArtifactPosts(typename Binding::ArtifactKind kind, typename Binding::TaskLane doneLane, typename Binding::TaskDomain doneDomain)
        : m_kind(kind), m_doneLane(doneLane), m_doneDomain(doneDomain) {}
    ArtifactPosts(const ArtifactPosts&) = delete;
    ArtifactPosts& operator=(const ArtifactPosts&) = delete;

    /**
     * @brief Posts one request (lock-free: it and its wait are posted to the graph's drain), whose address is released once `done`
     * ran. False when the graph refused it (shutting down): `done` does not run. The posting thread only.
     */
    bool Post(Graph& graph, ArtifactPayload input, Done done) {
        std::erase_if(m_waits, [](const auto& wait) { return wait->finished.load(std::memory_order_acquire); });
        const typename Graph::ArtifactKey key{m_kind, ++m_ids, 0};
        typename Graph::ArtifactIntent intent;
        intent.key = key;
        intent.desiredRevision = 1;
        intent.input = std::move(input);
        intent.requestFingerprint = key.primaryID;  // an input needs one: each request is its own
        const auto request = graph.PostRequest(std::move(intent), false);
        if (!request) return false;
        auto wait = std::make_shared<Wait>();
        // The done lane runs exactly one of these, once. Nothing else requests the address, so it is released after.
        auto finish = [&graph, key, done = std::move(done), weak = std::weak_ptr<Wait>(wait)](const ArtifactPayload& payload, std::string error) {
            done(payload, std::move(error));
            graph.Release(key);
            if (const auto held = weak.lock()) held->finished.store(true, std::memory_order_release);
        };
        wait->awaiter = graph.AwaitExact(request.Handle(), ArtifactReadiness::GpuReady, m_doneLane, m_doneDomain,
            [finish](const typename Graph::ArtifactSnapshot& snapshot) {
                if (snapshot.gpuSubmissions && snapshot.gpuSubmissions->Failed())
                    finish({}, snapshot.gpuSubmissions->Failure());
                else
                    finish(snapshot.payload, {});
            },
            [finish](const typename Graph::ArtifactTermination& termination) {
                finish({}, termination.error.empty() ? std::string("the build ended without a version") : termination.error);
            });
        m_waits.push_back(std::move(wait));
        return true;
    }

private:
    struct Wait {
        typename Graph::ArtifactAwaiter awaiter;
        std::atomic<bool> finished = false;
    };
    typename Binding::ArtifactKind m_kind;
    typename Binding::TaskLane m_doneLane;
    typename Binding::TaskDomain m_doneDomain;
    std::vector<std::shared_ptr<Wait>> m_waits;
    std::uint64_t m_ids = 0;
};

} // namespace org::async
