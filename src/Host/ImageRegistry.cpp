#include <ORGModuleServices/Host/ImageRegistry.h>

#include <Resources/Resource.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>

#include <algorithm>
#include <format>
#include <string_view>

namespace org::services::host {

namespace {
constexpr std::string_view kArea = "image registry";

std::string_view KindText(ImageRegistry::Kind kind) {
    switch (kind) {
    case ImageRegistry::Kind::Made:
        return "made by ORG";
    case ImageRegistry::Kind::Owned:
        return "native graph-owned";
    default:
        return "an import";
    }
}
}  // namespace

ImageRegistry::ImageRegistry(HostHooks hooks) : m_hooks(std::move(hooks)) {}

void ImageRegistry::Erase(Records::iterator record) {
    if (const auto mapped = m_imageOf.find(record->second.key); mapped != m_imageOf.end() && mapped->second == record->first)
        m_imageOf.erase(mapped);
    m_byImage.erase(record);
}

void ImageRegistry::Prune() {
    std::erase_if(m_byImage, [](const auto& record) { return record.second.resource.expired(); });
    std::erase_if(m_imageOf, [&](const auto& mapped) {
        const auto record = m_byImage.find(mapped.second);
        return record == m_byImage.end() || record->second.key != mapped.first;
    });
    m_pruneAt = (std::max<std::size_t>)(256, 2 * m_byImage.size());
}

void ImageRegistry::Register(std::uint64_t image, Entry entry) {
    if (!image || !entry.resource)
        return;
    const org::Resource* const key = entry.resource.get();
    // Declared before the lock, so a resource whose last reference this holds is released after the lock.
    std::shared_ptr<org::Resource> live;
    std::string duplicate;
    {
        const std::lock_guard lock(m_mutex);
        if (m_byImage.size() >= m_pruneAt)
            Prune();
        // A resource names one image. An entry under another image is stale.
        if (const auto mapped = m_imageOf.find(key); mapped != m_imageOf.end() && mapped->second != image) {
            if (const auto old = m_byImage.find(mapped->second); old != m_byImage.end() && old->second.key == key)
                m_byImage.erase(old);
            m_imageOf.erase(mapped);
        }
        if (const auto found = m_byImage.find(image); found != m_byImage.end()) {
            auto& record = found->second;
            live = record.resource.lock();
            if (live && record.key == key) {
                // The same resource again: its owner adds what it knows now.
                record.resource = entry.resource;
                if (entry.slot)
                    record.slot = entry.slot;
                if (entry.views)
                    record.views = std::move(entry.views);
                if (!entry.owner.empty())
                    record.owner = std::move(entry.owner);
                if (!entry.name.empty())
                    record.name = std::move(entry.name);
                if (entry.kind != Kind::Import)
                    record.kind = entry.kind;
                return;
            }
            if (live) {
                duplicate = std::format(
                    "image 0x{:X} has two live graph resources: '{}' ({}, from {}) and '{}' ({}, from {}). Each tracks the "
                    "image's layout, so their moves would race. The first must be retired before another resource of the image is registered.",
                    image, record.name, KindText(record.kind), record.owner, entry.name, KindText(entry.kind), entry.owner);
            } else {
                // The old resource is gone, and the handle names a new image.
                Erase(found);
            }
        }
        if (duplicate.empty()) {
            Record record;
            record.resource = entry.resource;
            record.key = key;
            record.slot = entry.slot;
            record.views = std::move(entry.views);
            record.owner = std::move(entry.owner);
            record.name = std::move(entry.name);
            record.kind = entry.kind;
            m_byImage.emplace(image, std::move(record));
            m_imageOf[key] = image;
        }
    }
    if (!duplicate.empty())
        m_hooks.Fail(kArea, duplicate);
}

void ImageRegistry::SetSlot(const org::Resource* resource, std::shared_ptr<org::VersionedTexture> slot) {
    if (!resource)
        return;
    const std::lock_guard lock(m_mutex);
    const auto mapped = m_imageOf.find(resource);
    if (mapped == m_imageOf.end())
        return;
    if (const auto record = m_byImage.find(mapped->second); record != m_byImage.end() && record->second.key == resource)
        record->second.slot = slot;
}

std::optional<ImageRegistry::Entry> ImageRegistry::Find(std::uint64_t image) {
    if (!image)
        return std::nullopt;
    // Declared before the lock, so the references it takes are released after the lock.
    std::optional<Entry> result;
    {
        const std::lock_guard lock(m_mutex);
        const auto found = m_byImage.find(image);
        if (found == m_byImage.end())
            return std::nullopt;
        Entry entry;
        entry.resource = found->second.resource.lock();
        if (!entry.resource)
            return std::nullopt;
        entry.slot = found->second.slot.lock();
        entry.views = found->second.views;
        entry.owner = found->second.owner;
        entry.name = found->second.name;
        entry.kind = found->second.kind;
        result = std::move(entry);
    }
    return result;
}

bool ImageRegistry::Rekey(std::uint64_t oldImage, std::uint64_t newImage) {
    if (!oldImage || !newImage || oldImage == newImage)
        return false;
    std::string duplicate;
    {
        const std::lock_guard lock(m_mutex);
        const auto found = m_byImage.find(oldImage);
        if (found == m_byImage.end())
            return false;
        if (const auto existing = m_byImage.find(newImage); existing != m_byImage.end()) {
            if (!existing->second.resource.expired() && existing->second.key != found->second.key)
                duplicate = std::format("image 0x{:X} has two live graph resources after a relocation: '{}' ({}, from {}) moved into it, and '{}' "
                                        "({}, from {}) is registered for it.",
                    newImage, found->second.name, KindText(found->second.kind), found->second.owner, existing->second.name,
                    KindText(existing->second.kind), existing->second.owner);
            else
                Erase(existing);
        }
        if (duplicate.empty()) {
            Record record = std::move(found->second);
            m_byImage.erase(found);
            m_imageOf[record.key] = newImage;
            m_byImage.emplace(newImage, std::move(record));
        }
    }
    if (!duplicate.empty())
        m_hooks.Fail(kArea, duplicate);
    return true;
}

std::size_t ImageRegistry::RekeyAll(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& moves) {
    std::string duplicate;
    std::size_t moved = 0;
    {
        const std::lock_guard lock(m_mutex);
        // Out first, so a move into an image another entry of the batch leaves finds it free.
        std::vector<std::pair<std::uint64_t, Record>> taken;
        taken.reserve(moves.size());
        for (const auto& [from, to] : moves) {
            if (!from || !to || from == to)
                continue;
            const auto found = m_byImage.find(from);
            if (found == m_byImage.end())
                continue;
            taken.emplace_back(to, std::move(found->second));
            m_byImage.erase(found);
        }
        for (auto& [to, record] : taken) {
            if (const auto existing = m_byImage.find(to); existing != m_byImage.end()) {
                if (!existing->second.resource.expired() && existing->second.key != record.key) {
                    if (duplicate.empty())
                        duplicate = std::format("image 0x{:X} has two live graph resources after a relocation: '{}' ({}, from {}) moved into it, and "
                                                "'{}' ({}, from {}) is registered for it.",
                            to, record.name, KindText(record.kind), record.owner, existing->second.name, KindText(existing->second.kind),
                            existing->second.owner);
                    continue;
                }
                Erase(existing);
            }
            m_imageOf[record.key] = to;
            m_byImage.emplace(to, std::move(record));
            ++moved;
        }
    }
    if (!duplicate.empty())
        m_hooks.Fail(kArea, duplicate);
    return moved;
}

void ImageRegistry::Retire(const org::Resource* resource) {
    if (!resource)
        return;
    const std::lock_guard lock(m_mutex);
    const auto mapped = m_imageOf.find(resource);
    if (mapped == m_imageOf.end())
        return;
    if (const auto record = m_byImage.find(mapped->second); record != m_byImage.end() && record->second.key == resource)
        m_byImage.erase(record);
    m_imageOf.erase(mapped);
}

}  // namespace org::services::host
