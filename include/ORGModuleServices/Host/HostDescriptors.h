#pragma once

// Descriptors a host makes outside a graph's declarations: samplers, and views of resources the graph does not track.

#include <ORGModuleServices/Host/HostHooks.h>

#include <Render/OwnedDescriptorBinding.h>
#include <rhi.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace org::services::host {

// Inside a graph callback it uses that graph's descriptor service, else the host's, which exists before any graph is built. No
// host is fatal.
class HostDescriptors {
public:
    // deviceOwner keeps the device alive for the descriptors.
    HostDescriptors(HostHooks hooks, std::function<std::shared_ptr<const void>()> deviceOwner)
        : m_hooks(std::move(hooks)), m_deviceOwner(std::move(deviceOwner)) {}

    // The one sampler of a description, kept while the service lives. Fatal when the backend cannot make it.
    OwnedDescriptorBinding Sampler(const rhi::SamplerDesc& desc) const;
    // Sampler for a description that is not the host's own, such as a user file's: empty on failure, with why.
    OwnedDescriptorBinding TrySampler(const rhi::SamplerDesc& desc, std::string& why) const;
    // The caller keeps the resource in its shader-read layout while a shader may read it. Fatal when the backend cannot make it.
    OwnedDescriptorBinding ShaderResourceView(rhi::Resource resource, std::shared_ptr<const void> owner, const rhi::SrvDesc& desc) const;

private:
    HostHooks m_hooks;
    std::function<std::shared_ptr<const void>()> m_deviceOwner;
};

}  // namespace org::services::host
