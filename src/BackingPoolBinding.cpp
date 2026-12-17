#include "BackingPoolBinding.h"

#include <utility>

#include "Resources/Buffers/Buffer.h"

namespace org::services::detail {

void InstallConsumerLeaseFactory(Buffer& buffer, std::function<std::shared_ptr<const void>()> factory) {
    buffer.SetSemanticConsumerLeaseFactory(std::move(factory));
}

void RenewBackingVersion(Buffer& buffer) { buffer.RenewBackingVersion(); }

} // namespace org::services::detail
