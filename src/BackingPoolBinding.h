#pragma once

#include <functional>
#include <memory>

namespace org {
class Buffer;
}

namespace org::services::detail {

// Installs a pooled backing's binding-consumer pin factory on its buffer (Resource::SetSemanticConsumerLeaseFactory). These two
// are the only uses of org::Buffer's definition by the pool, kept in their own translation unit (BackingPoolBinding.cpp) so the pool itself builds
// against MS headers alone (standalone tests link tests/Buffers/NoBufferBinding.cpp instead).
void InstallConsumerLeaseFactory(Buffer& buffer, std::function<std::shared_ptr<const void>()> factory);

// The pool hands the backing out again: whatever a move made of its last version, its next one is an ordinary current version
// (BackingVersionOwner::RenewBackingVersion).
void RenewBackingVersion(Buffer& buffer);

} // namespace org::services::detail
