#pragma once

// Reflection of compiled shader stages: SPIR-V read word by word, DXIL read through the dxcompiler.dll already loaded in
// the process (the one a ShaderCompiler loads). Pure functions, any thread. Needs no device.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace org::services {

// How a DXIL stage's registers map to the binding numbers of the host's SPIR-V builds (DXC's -fvk-<b|t|s|u>-shift), so
// both formats reflect to the same numbers. Every DXIL binding is in set 0.
struct DxilBindingLayout {
    static constexpr uint32_t kNoRegister = ~0u;
    uint32_t constantBufferShift = 0;  // b registers
    uint32_t textureShift = 0;         // t registers: textures, texel buffers, structured and byte address buffers
    uint32_t samplerShift = 0;         // s registers
    uint32_t unorderedShift = 0;       // u registers and any other kind
    // A constant buffer register the host feeds as push data. It is left out of the bindings. kNoRegister keeps them all.
    uint32_t pushConstantRegister = kNoRegister;
};

// What a stage declares: inputs by semantic, the bindings its code uses, constant buffer members and its outputs.
// Written for DXC's output in both formats.
struct ShaderReflection {
    struct Input {
        std::string semantic;  // e.g. "TEXCOORD" from DXC's "in.var.TEXCOORD1"
        uint32_t semanticIndex;
        uint32_t location;     // the SPIR-V location, or the DXIL signature register
    };

    enum class BindingKind : uint32_t {
        ConstantBuffer,
        Texture,
        Sampler,
        StorageBuffer,  // structured or byte address buffers
        Other,
    };

    struct Binding {
        uint32_t set;
        uint32_t binding;
        BindingKind kind;
    };

    // A constant buffer member. DXC keeps every member of a kept cbuffer, used or not, with the cbuffer's layout.
    struct BlockMember {
        std::string block;
        std::string name;
        uint32_t offset;  // bytes from the block's start
    };

    static constexpr uint32_t kNoLocation = ~0u;

    enum class ComponentType : uint8_t { Uint = 1, Sint = 2, Float = 3 };

    // A stage input or output with its shape, every one the module declares, built-ins included.
    struct StageVariable {
        // Without its index. The UserSemantic decoration (DXC's -fspv-reflect), else the variable's name.
        std::string semantic;
        uint32_t semanticIndex = 0;
        uint32_t location = kNoLocation;  // kNoLocation for a built-in
        bool builtIn = false;
        uint32_t components = 0;  // in one register
        uint32_t registers = 0;   // more than one for an array or a matrix
        ComponentType type = ComponentType::Float;  // a bool reads as Uint
        uint32_t interpolation = 0;  // the SPIR-V decoration (NoPerspective, Flat, Centroid or Sample), 0 for none
    };

    // A constant buffer member's place in the D3D layout.
    struct ConstantMember {
        std::string name;
        uint32_t offset = 0;    // bytes from the buffer's start
        uint32_t size = 0;      // bytes, without padding after its last row or element
        uint32_t elements = 0;  // 0 if it is not an array
    };

    struct ConstantBuffer {
        std::string name;   // the cbuffer's name
        uint32_t size = 0;  // to the end of its last member
        std::vector<ConstantMember> members;
    };

    std::vector<Input> inputs;
    std::vector<Binding> bindings;
    std::vector<BlockMember> blockMembers;
    // The stage outputs' locations (SPIR-V) or render target indices (DXIL), a bit each.
    uint32_t outputLocations = 0;
    // SPIR-V only, in declaration order. Empty for DXIL.
    std::vector<StageVariable> stageInputs;
    std::vector<StageVariable> stageOutputs;
    // Every constant buffer in declaration order, with every member, used or not. SPIR-V lists each Uniform block
    // (named by its type, without DXC's "type." prefix), DXIL each buffer DXC's reflection reports.
    std::vector<ConstantBuffer> constantBuffers;

    // Parses a SPIR-V module, or a DXIL container through ReflectDxil with a_dxilLayout. False if it is neither, or if
    // DXIL cannot be read here.
    bool Parse(std::span<const std::byte> a_module, const DxilBindingLayout& a_dxilLayout = {});
};

// Whether a_binary is a DXIL container.
bool IsDxil(std::span<const std::byte> a_binary);

// A DXIL stage's reflection, with bindings numbered by a_layout. False when no dxcompiler.dll is loaded, when DXC
// cannot read it, or when the library was built without DXIL reflection.
bool ReflectDxil(std::span<const std::byte> a_dxil, ShaderReflection& a_out, const DxilBindingLayout& a_layout = {});

// A DXIL pixel stage's depth-related facts. A stage that cannot be read is treated as deferring depth.
struct DxilFragmentFacts {
    // Whether the stage defeats early depth testing: it discards, writes depth or the sample mask, or writes memory
    // (texture and typed buffer stores, atomics). Raw buffer stores are not counted.
    bool defersDepth = true;
    bool exportsDepth = false;
    bool exportsSampleMask = false;
};
DxilFragmentFacts DxilFragment(std::span<const std::byte> a_dxil);

// A SPIR-V fragment stage's facts that decide when the GPU can test depth, read word by word.
struct SpirvFragmentFacts {
    bool known = false;              // a SPIR-V module that parsed
    bool earlyTests = false;         // EarlyFragmentTests ([earlydepthstencil])
    bool writesMemory = false;       // stores through storage buffer, physical or image pointers, image writes or atomics
    bool discards = false;           // OpKill, OpTerminateInvocation or OpDemoteToHelperInvocation
    bool exportsDepth = false;
    bool exportsSampleMask = false;
};
// a_module's facts. A module that does not parse as SPIR-V is not known.
SpirvFragmentFacts SpirvFragment(std::span<const std::byte> a_module);

}
