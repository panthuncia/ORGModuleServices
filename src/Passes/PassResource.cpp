#include <ORGModuleServices/Passes/PassResource.h>

#include "Render/PassBuilders.h"
#include "Resources/Buffers/VersionedBuffer.h"
#include "Resources/ExternalTextureResource.h"
#include "Resources/PixelBuffer.h"
#include "Resources/VersionedTexture.h"

namespace org::services::passes {

std::optional<PassResource::Size> PassResource::SizeIn(const FramePreparationContext& preparation) const {
    // As VersionedResource::SelectVersion binds it.
    std::shared_ptr<Resource> bound = m_plain;
    if (m_slot) {
        std::shared_ptr<const TextureVersion> version;
        if (preparation.preparationData)
            if (const auto* versions = preparation.preparationData->Get<IResourceVersions>()) version = versions->FindTexture(*m_slot);
        if (!version) version = m_slot->Current();
        if (!version) return {};
        bound = version->resource;
    }
    Size size;
    if (const auto* external = dynamic_cast<const ExternalTextureResource*>(bound.get()))
        size = { external->GetWidth(), external->GetHeight() };
    else if (const auto* texture = dynamic_cast<const PixelBuffer*>(bound.get()))
        size = { texture->GetWidth(), texture->GetHeight() };
    if (!size.width || !size.height) return {};
    return size;
}

const IResourceResolver* PassResource::DeclaredResolver() const {
    if (m_slot) return m_slot.get();
    return m_buffer.get();
}

}  // namespace org::services::passes
