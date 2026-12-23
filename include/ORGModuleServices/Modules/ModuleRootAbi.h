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
// - parameter 1, register b5: ResourceDescriptorIndices, 96 uints that ORG fills from the pipeline's named slots. A
//   shader sees the first 64; one that names more defines ORG_DESCRIPTOR_SLOTS_96 before its includes;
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
inline constexpr uint32_t NumResourceDescriptorIndicesRootConstants = 96;
inline constexpr uint32_t NumIndirectCommandSignatureRootConstants = 5;

// The pass constants by slot (register b4), named as shaders read them (orgModuleAbi.hlsli's UintRootConstant0..47), so a
// root-constant header shared by a shader and its pass (#define MY_PASS_COUNT UintRootConstant3) indexes MiscConstants in
// C++ too. A host that names them itself takes these instead (BasicRenderer: `using enum` in Extensions/ShaderBuffers.h).
enum MiscUintRootConstant : uint32_t {
    UintRootConstant0,
    UintRootConstant1,
    UintRootConstant2,
    UintRootConstant3,
    UintRootConstant4,
    UintRootConstant5,
    UintRootConstant6,
    UintRootConstant7,
    UintRootConstant8,
    UintRootConstant9,
    UintRootConstant10,
    UintRootConstant11,
    UintRootConstant12,
    UintRootConstant13,
    UintRootConstant14,
    UintRootConstant15,
    UintRootConstant16,
    UintRootConstant17,
    UintRootConstant18,
    UintRootConstant19,
    UintRootConstant20,
    UintRootConstant21,
    UintRootConstant22,
    UintRootConstant23,
    UintRootConstant24,
    UintRootConstant25,
    UintRootConstant26,
    UintRootConstant27,
    UintRootConstant28,
    UintRootConstant29,
    UintRootConstant30,
    UintRootConstant31,
    UintRootConstant32,
    UintRootConstant33,
    UintRootConstant34,
    UintRootConstant35,
    UintRootConstant36,
    UintRootConstant37,
    UintRootConstant38,
    UintRootConstant39,
    UintRootConstant40,
    UintRootConstant41,
    UintRootConstant42,
    UintRootConstant43,
    UintRootConstant44,
    UintRootConstant45,
    UintRootConstant46,
    UintRootConstant47
};
static_assert(UintRootConstant47 + 1 == NumMiscUintRootConstants);

// ORG binds the descriptor-index table and reads the indirect constants by these.
static_assert(ResourceDescriptorIndicesRootSignatureIndex == org::shaderapi::kResourceDescriptorIndicesRootParameter);
static_assert(NumResourceDescriptorIndicesRootConstants == org::shaderapi::kNumResourceDescriptorIndicesRootConstants);
static_assert(IndirectCommandSignatureRegister == org::shaderapi::kIndirectCommandSignatureRootParameter);
static_assert(NumIndirectCommandSignatureRootConstants == org::shaderapi::kNumIndirectCommandSignatureRootConstants);

} // namespace org::modules::abi
