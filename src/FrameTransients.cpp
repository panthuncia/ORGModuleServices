#include <ORGModuleServices/FrameTransients.h>

#include <stdexcept>

#include <Resources/Buffers/Buffer.h>
#include <Resources/PixelBuffer.h>

namespace org::services {

namespace {

void MaterializeAlone(Resource& resource) {
    if (auto* texture = dynamic_cast<PixelBuffer*>(&resource)) texture->Materialize();
    else if (auto* buffer = dynamic_cast<Buffer*>(&resource)) buffer->Materialize();
    else throw std::invalid_argument("FrameTransients: '" + resource.GetName() + "' is neither a PixelBuffer nor a Buffer");
}

} // namespace

std::shared_ptr<const BufferVersion> PlacementVersions::Find(const VersionedBuffer& buffer) const noexcept {
    for (const auto& [resource, version] : m_buffers)
        if (resource->Key() == buffer.Key()) return version;
    return nullptr;
}

std::shared_ptr<const TextureVersion> PlacementVersions::FindTexture(const VersionedTexture& texture) const noexcept {
    for (const auto& [resource, version] : m_textures)
        if (resource->Key() == texture.Key()) return version;
    return nullptr;
}

void PlacementVersions::AdoptAll() const {
    for (const auto& [resource, version] : m_buffers) resource->Adopt(version);
    for (const auto& [resource, version] : m_textures) resource->Adopt(version);
}

bool PlacementVersions::Has(uint64_t slotID) const noexcept {
    for (const auto& [resource, version] : m_buffers)
        if (resource->SlotID() == slotID) return true;
    for (const auto& [resource, version] : m_textures)
        if (resource->SlotID() == slotID) return true;
    return false;
}

std::shared_ptr<VersionedResource> FrameTransients::Make(Factory make) {
    auto first = make();
    if (!first) throw std::invalid_argument("FrameTransients: the factory made no resource");
    MaterializeAlone(*first);
    std::shared_ptr<VersionedResource> resource;
    if (auto texture = std::dynamic_pointer_cast<PixelBuffer>(first)) resource = VersionedTexture::Create(std::move(texture));
    else resource = VersionedBuffer::Create(std::dynamic_pointer_cast<Buffer>(first));
    std::scoped_lock lock(m_mutex);
    std::erase_if(m_entries, [](const auto& entry) { return entry.second.resource.expired(); });
    m_entries[resource->SlotID()] = {resource, std::move(make)};
    return resource;
}

void FrameTransients::MakeVersions(const FramePlacementVersion& layout, std::span<const FramePlacementVersion::ChangedVersion> changed,
    PlacementVersions& into) {
    std::vector<std::pair<std::shared_ptr<VersionedResource>, Factory>> wanted;
    {
        std::scoped_lock lock(m_mutex);
        for (const auto& change : changed) {
            const auto found = m_entries.find(change.slotID);
            if (found == m_entries.end()) continue;
            if (auto resource = found->second.resource.lock()) wanted.emplace_back(std::move(resource), found->second.make);
        }
    }
    for (const auto& [resource, make] : wanted) {
        auto next = make();
        if (!MaterializeAtPlacement(layout, resource->SlotID(), *next)) MaterializeAlone(*next);
        if (auto texture = std::dynamic_pointer_cast<VersionedTexture>(resource))
            into.m_textures.emplace_back(texture, texture->Make(std::dynamic_pointer_cast<PixelBuffer>(std::move(next))));
        else if (auto buffer = std::dynamic_pointer_cast<VersionedBuffer>(resource))
            into.m_buffers.emplace_back(buffer, buffer->Make(std::dynamic_pointer_cast<Buffer>(std::move(next))));
    }
}

} // namespace org::services
