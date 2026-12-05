#pragma once

#include <cstdint>

#include <rhi.h>

namespace org::modules::abi {

enum class ModuleLayoutKind : uint8_t {
    Compute,   // compute pipelines and their command signatures
    Graphics,  // graphics pipelines (input assembler allowed) and their command signatures
};

// Creates the ABI v1 pipeline layout (ModuleRootAbi.h) on a BasicRHI device, as BasicRenderer's PSOManager creates its
// standard layouts, for a host that has none of its own. The caller keeps `out` alive for as long as a pipeline or
// command signature made on it.
rhi::Result CreateModulePipelineLayout(rhi::Device device, ModuleLayoutKind kind, rhi::PipelineLayoutPtr& out) noexcept;

} // namespace org::modules::abi
