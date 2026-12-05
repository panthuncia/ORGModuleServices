#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

namespace org { class PixelBuffer; }

namespace org::modules {

// Hints a module gives the host's temporal upscaler. BasicRenderer implements it with br::render::SetUpscalerReactiveMask.
class IUpscalerHintsService {
public:
    static constexpr std::string_view kId = "org.modules.upscaler-hints";
    static constexpr uint32_t kVersion = 1;

    virtual ~IUpscalerHintsService() = default;

    // A reactive mask, for a module that blends something over the scene colour which the frame's motion vectors and
    // depth do not describe (hair's composite). A single-channel texture at the render resolution with a shader resource
    // view: 0 where the upscaler treats the pixel as usual, up to 1 where it takes the current frame over its history. The
    // module owns it and writes all of it every frame before the host's upscaling. Null removes it. One mask at a time: a
    // second module replaces the first's. Call it on the render thread, from a pass's update.
    virtual void SetReactiveMask(std::shared_ptr<org::PixelBuffer> mask) = 0;
};

} // namespace org::modules
