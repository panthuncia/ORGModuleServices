#include <ORGModuleServices/Host/HostHooks.h>

#include <OpenRenderGraph/Host/GraphHostClass.h>

namespace org::services::host {

bool HostHooks::IsRenderOwner() const {
    if (isRenderOwner)
        return isRenderOwner();
    const auto* live = Host();
    return live && live->IsOwnerThread();
}

void HostHooks::Fail(std::string_view area, const std::string& message) const {
    if (fatal)
        fatal(area, message);
    std::terminate();
}

}  // namespace org::services::host
