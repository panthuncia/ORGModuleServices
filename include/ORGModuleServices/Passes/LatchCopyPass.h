#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace org {
class LatchBlock;
class RenderPass;
class Resource;
class RunGate;
}

namespace org::services {

// A part of the run's latch region, copied to the start of a buffer.
struct LatchPart {
    std::shared_ptr<Resource> target;
    uint32_t offset = 0, bytes = 0;
};

// Copies parts of the latch into buffers, which many readers read faster. Runs that left gate's entry closed need no copy,
// though a kept recording may still make it.
std::shared_ptr<RenderPass> MakeLatchCopyPass(std::vector<LatchPart> parts, std::shared_ptr<const LatchBlock> latch,
    std::shared_ptr<const RunGate> gate = {}, uint32_t entry = 0);

}  // namespace org::services
