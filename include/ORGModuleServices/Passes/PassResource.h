#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace org {
class IResourceResolver;
class Resource;
class VersionedBuffer;
class VersionedTexture;
struct FramePreparationContext;
}

namespace org::services::passes {

enum class PassKind : uint8_t { Compute, Copy, Render };

// A resource as the passes of a list (PassList.h) declare it: a slot whose versions change without a graph build, or a plain
// resource. ORG's pass builder takes it as it is (SelfDeclaringResource).
class PassResource {
public:
    PassResource() = default;
    PassResource(std::nullptr_t) {}
    template<class T>
    PassResource(std::shared_ptr<T> resource) : m_plain(std::move(resource)) {}
    PassResource(std::shared_ptr<VersionedTexture> slot) : m_slot(std::move(slot)) {}
    PassResource(std::shared_ptr<VersionedBuffer> buffer) : m_buffer(std::move(buffer)) {}

    // The name to register it under with each graph (PassList::Finished::resources). Empty when the host registers it itself.
    PassResource Named(std::string name) && {
        m_name = std::move(name);
        return std::move(*this);
    }
    const std::string& Name() const { return m_name; }

    explicit operator bool() const { return m_slot || m_buffer || m_plain; }
    friend bool operator==(const PassResource& left, const PassResource& right) {
        return left.m_slot == right.m_slot && left.m_buffer == right.m_buffer && left.m_plain == right.m_plain;
    }

    const std::shared_ptr<VersionedTexture>& Slot() const { return m_slot; }
    const std::shared_ptr<VersionedBuffer>& Buffer() const { return m_buffer; }
    const std::shared_ptr<Resource>& Plain() const { return m_plain; }

    struct Size {
        uint32_t width = 0, height = 0;
    };
    // In a pass's Prepare: the size of the texture version that the graph binds for it. Empty without one.
    std::optional<Size> SizeIn(const FramePreparationContext& preparation) const;

    const IResourceResolver* DeclaredResolver() const;
    std::shared_ptr<Resource> DeclaredResource() const { return m_plain; }

private:
    std::string m_name;
    std::shared_ptr<VersionedTexture> m_slot;
    std::shared_ptr<VersionedBuffer> m_buffer;
    std::shared_ptr<Resource> m_plain;
};

}  // namespace org::services::passes
