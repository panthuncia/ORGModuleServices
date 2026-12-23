#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include <rhi.h>

#include "Resources/ResourceStateTracker.h"

namespace org { class Resource; }

// Copies of a graph resource's end-of-frame contents to the CPU, for a module's diagnostics and captures. BasicRenderer
// implements it with ReadbackCaptureService::RequestReadbackCaptureAfterGraph.
namespace org::modules {

struct ReadbackResult {
    std::vector<std::byte> data;
    // A texture's subresources in the data, mip-major within each slice (D3D12 subresource order). Empty for a buffer.
    std::vector<rhi::CopyableFootprint> layouts;
    rhi::Format format = rhi::Format::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
};

// Runs on the host's render thread after the copy's frame completed on the GPU, and may request again. A request the
// host could not serve (the frame never ran, the host shut down) may never run its callback. One whose copy the host could not
// make may be answered with no data, so check the size.
using ReadbackCallback = std::function<void(ReadbackResult&&)>;

class IReadbackService {
public:
    static constexpr std::string_view kId = "org.modules.readback";

    virtual ~IReadbackService() = default;

    // The resource as the frame's last pass left it, copied after the frame's submission without touching the graph. The
    // host holds a reference until the callback. A resource the graph aliases has no end-of-frame contents. Any thread.
    // Returns false when the request was refused (no resource, no callback, shutting down).
    virtual bool RequestAfterGraph(org::Resource* resource, const org::RangeSpec& range, ReadbackCallback callback) = 0;

    // The same for a graph resource by its name in the host's graph (a module passes the name its bindings resolve to, or
    // a name it owns), resolved in the frame that runs.
    virtual bool RequestAfterGraph(std::string_view resourceName, const org::RangeSpec& range, ReadbackCallback callback) = 0;
};

} // namespace org::modules
