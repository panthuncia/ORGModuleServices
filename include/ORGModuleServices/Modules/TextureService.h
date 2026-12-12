#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <rhi.h>

namespace org { class Resource; }

// Textures a module makes once with their contents (lookup tables, noise), through the host's texture path, so they live
// where the host keeps its other always-resident textures (its residency, its memory accounting) and are uploaded by its
// upload path. The module keeps the returned resource for as long as it needs it (a Persistent export: Module_Resource_
// Ownership.md section 2); the host keeps nothing.
namespace org::modules {

// A 2D texture with one mip and its texels.
struct ResidentTextureDesc {
    std::string name;        // the resource's debug name
    std::string usageHint;   // the host's memory accounting group, empty for the host's default
    rhi::Format format = rhi::Format::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t channels = 1;          // components per texel
    uint32_t bytesPerTexel = 0;     // the format's size
    std::span<const std::byte> texels; // width * height * bytesPerTexel bytes, row-major, rows tightly packed
};

class ITextureService {
public:
    static constexpr std::string_view kId = "org.modules.texture";

    virtual ~ITextureService() = default;

    // A shader-readable texture holding the texels, uploaded before any frame reads it. Throws when it cannot make one. The
    // texels are copied before it returns.
    virtual std::shared_ptr<org::Resource> CreateResidentTexture(const ResidentTextureDesc& desc) = 0;
};

} // namespace org::modules
