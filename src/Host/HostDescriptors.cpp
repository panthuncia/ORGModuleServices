#include <ORGModuleServices/Host/HostDescriptors.h>

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/DescriptorServiceAccess.h>
#include <Render/Runtime/IDescriptorService.h>

#include <exception>

namespace org::services::host {

namespace {

constexpr std::string_view kArea = "host descriptors";

// What make gives of the descriptor service, with why when it is empty.
template<class Make>
OwnedDescriptorBinding From(const HostHooks& hooks, std::string_view what, std::string& why, const Make& make) {
    std::shared_ptr<runtime::IDescriptorService> retained;
    auto* service = runtime::GetActiveDescriptorService();
    if (auto* live = service ? nullptr : hooks.Host()) {
        if (const auto* graph = org::host::Graph(*live)) retained = graph->RetainDescriptorService();
        if (!retained) retained = org::host::GetRuntime(*live).Descriptors();
        service = retained.get();
    }
    if (!service) hooks.Fail(kArea, std::string(what) + " was asked for without a descriptor service (the graph host does not run)");
    try {
        auto binding = make(*service);
        if (!binding) why = "the backend could not create " + std::string(what);
        return binding;
    } catch (const std::exception& error) {
        why = "the backend could not create " + std::string(what) + ": " + error.what();
        return {};
    }
}

}  // namespace

OwnedDescriptorBinding HostDescriptors::TrySampler(const rhi::SamplerDesc& desc, std::string& why) const {
    return From(m_hooks, "a sampler", why, [&](runtime::IDescriptorService& service) { return service.SharedSampler(m_deviceOwner(), desc); });
}

OwnedDescriptorBinding HostDescriptors::Sampler(const rhi::SamplerDesc& desc) const {
    std::string why;
    auto binding = TrySampler(desc, why);
    if (!binding) m_hooks.Fail(kArea, why);
    return binding;
}

OwnedDescriptorBinding HostDescriptors::ShaderResourceView(rhi::Resource resource, std::shared_ptr<const void> owner, const rhi::SrvDesc& desc) const {
    std::string why;
    auto binding = From(m_hooks, "a shader resource view", why, [&](runtime::IDescriptorService& service) {
        return service.CreateOwnedShaderResourceView(m_deviceOwner(), resource, std::move(owner), desc);
    });
    if (!binding) m_hooks.Fail(kArea, why);
    return binding;
}

}  // namespace org::services::host
