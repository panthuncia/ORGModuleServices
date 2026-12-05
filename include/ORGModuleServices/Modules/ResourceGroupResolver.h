#pragma once

#include <atomic>
#include <memory>
#include <vector>

#include "Interfaces/IResourceResolver.h"
#include "Resources/ResourceGroup.h"

namespace org::modules {

// Resolves to a resource group's children, its declaration state cached per content version: a module declares a group whose
// members change (page pool slabs, per-view targets) through it.
class ResourceGroupResolver : public org::ClonableResolver<ResourceGroupResolver> {
public:
    ResourceGroupResolver() = default;

    explicit ResourceGroupResolver(const std::shared_ptr<org::ResourceGroup>& resourceGroup)
        : m_resourceGroup(resourceGroup) {
    }

    std::vector<std::shared_ptr<org::Resource>> Resolve() const override {
		return m_resourceGroup->GetChildren();
    }

    uint64_t DeclarationVersionHint() const noexcept override {
        return m_resourceGroup ? m_resourceGroup->GetContentVersion() : 0;
    }

    std::shared_ptr<const org::ResolverDeclarationState> CaptureDeclarationState() const override {
        auto state = std::make_shared<org::ResolverDeclarationState>();
        if (!m_resourceGroup) return state;
        const auto version = m_resourceGroup->GetContentVersion();
        if (const auto cached = m_cache->state.load(std::memory_order_acquire);
            cached && cached->contentRevision == version) return cached;
        state->dependencyIdentity = m_resourceGroup->DependencyIdentity();
        state->resourceSetIdentity = { version, 0x7267726f75700001ull };
        state->contentRevision = version;
        state->resources = std::make_shared<const org::ResolverResourceList>(m_resourceGroup->GetChildren());
        state->waits = std::make_shared<const std::vector<org::ExternalTimelinePoint>>();
        state->tracked = true;
        m_cache->state.store(state, std::memory_order_release);
        return state;
    }

private:
    struct Cache {
        // The dependency identity belongs to the ResourceGroup, so resolvers
        // wrapping the same group share declaration caches and persistent groups.
        std::atomic<std::shared_ptr<const org::ResolverDeclarationState>> state;
    };
    std::shared_ptr<org::ResourceGroup> m_resourceGroup;
    std::shared_ptr<Cache> m_cache = std::make_shared<Cache>();
};

} // namespace org::modules
