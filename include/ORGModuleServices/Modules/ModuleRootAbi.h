#pragma once

#include <cstdint>

#include "Render/ShaderAPI.h"

// The module shader ABI, version 1: the root layout a module's pipelines are built on and its shaders read through
// shaders/Modules/orgModuleAbi.hlsli. It is BasicRenderer's standard layout exactly (its Extensions/ShaderBuffers.h and
// shaders/Include/cbuffers.hlsli), so BasicRenderer's pipelines and module pipelines bind on one layout. The names are
// BasicRenderer's, so a host can static_assert each against its own.
//
// Three root parameters, all root constants visible to every stage, plus two static samplers:
// - parameter 0, register b4: MiscUintRootConstants, 48 uints a pass sets itself (UintRootConstant0..47);
// - parameter 1, register b5: ResourceDescriptorIndices, 64 uints that ORG fills from the pipeline's named slots;
// - parameter 2, register b6: IndirectCommandSignatureRootConstants, 5 uints, which an indirect command's leading
//   constants write (or a pass, as plain root constants);
// - s0 point-clamp and s1 linear-clamp.
namespace org::modules::abi {

inline constexpr uint32_t kModuleRootAbiVersion = 1;

// Root parameter indices: the order of the layout's parameters (what rhi::IndirectArg's rootConstants.rootIndex names).
inline constexpr uint32_t MiscUintRootParameterIndex = 0;
inline constexpr uint32_t ResourceDescriptorIndicesRootParameterIndex = 1;
inline constexpr uint32_t IndirectCommandSignatureRootSignatureIndex = 2;  // BasicRenderer's name; a parameter index
inline constexpr uint32_t NumRootSignatureParameters = 3;

// Shader registers (space 0).
inline constexpr uint32_t MiscUintRootSignatureIndex = 4;                   // b4
inline constexpr uint32_t ResourceDescriptorIndicesRootSignatureIndex = 5;  // b5
inline constexpr uint32_t IndirectCommandSignatureRegister = 6;             // b6
inline constexpr uint32_t PointClampSamplerRegister = 0;                    // s0
inline constexpr uint32_t LinearClampSamplerRegister = 1;                   // s1

// Constant counts.
inline constexpr uint32_t NumMiscUintRootConstants = 48;
inline constexpr uint32_t NumResourceDescriptorIndicesRootConstants = 64;
inline constexpr uint32_t NumIndirectCommandSignatureRootConstants = 5;

// ORG binds the descriptor-index table and reads the indirect constants by these.
static_assert(ResourceDescriptorIndicesRootSignatureIndex == org::shaderapi::kResourceDescriptorIndicesRootParameter);
static_assert(NumResourceDescriptorIndicesRootConstants == org::shaderapi::kNumResourceDescriptorIndicesRootConstants);
static_assert(IndirectCommandSignatureRegister == org::shaderapi::kIndirectCommandSignatureRootParameter);
static_assert(NumIndirectCommandSignatureRootConstants == org::shaderapi::kNumIndirectCommandSignatureRootConstants);

} // namespace org::modules::abi
