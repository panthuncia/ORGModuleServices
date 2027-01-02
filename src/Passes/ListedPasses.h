#pragma once

// The pass classes that a PassList makes from its descriptions.

#include <ORGModuleServices/Passes/PassList.h>

#include "Render/LatchBlock.h"
#include "Render/RunGate.h"
#include "Render/RunSlots.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace org::services::passes {

// A pass's handle table: made when a recording first needs it, and again only when its indices change.
struct TableCache {
    std::mutex mutex;
    std::vector<uint32_t> words;
    std::shared_ptr<LatchBlock> block;
};

// What a pass is made from at a graph build. Only its table's buffer comes later. The step's name is the pass's whole name.
template<class Step>
struct Spec {
    std::shared_ptr<const PassListHost> host;
    Step step;
    std::shared_ptr<const LatchBlock> latch;
    std::shared_ptr<const RunGate> gate;
    std::shared_ptr<const LatchBlock> own = {};  // what the pass's prepare writes
    std::shared_ptr<TableCache> table = std::make_shared<TableCache>();
};

struct CustomSpec {
    std::shared_ptr<const PassListHost> host;
    detail::CustomPass pass;
    std::shared_ptr<const RunGate> gate = {};
    uint32_t entry = 0;
    std::shared_ptr<RunSlots<void>> data = {};
};

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Draw>> spec);
std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Dispatch>> spec);
std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Copy>> spec);
std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Clear>> spec);
std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const CustomSpec> spec);
// A Copy as a fullscreen draw into the depth target.
std::shared_ptr<RenderPass> MakeDepthCopyPass(std::shared_ptr<const Spec<Copy>> spec, const DepthCopyProgram& program);

}  // namespace org::services::passes
