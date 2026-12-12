// Standalone pool tests: their backings have no real org::Buffer, so the pin factory is dropped and renewals are only counted.
// Stands in for src/BackingPoolBinding.cpp, which needs OpenRenderGraph's Buffer definition.
#include "../../src/BackingPoolBinding.h"

namespace org::services::detail {

int renewedBackings = 0;

void InstallConsumerLeaseFactory(Buffer&, std::function<std::shared_ptr<const void>()>) {}
void RenewBackingVersion(Buffer&) { ++renewedBackings; }

} // namespace org::services::detail
