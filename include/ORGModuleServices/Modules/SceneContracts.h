#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Scene data shapes a host and its modules agree on (C++ side; shaders/Modules/orgSceneContracts.hlsli is the HLSL side).
// A host satisfies them by writing its buffers in these layouts, or with an adapter pass that writes contract buffers from
// its own. The layouts are BasicRenderer's (CameraInfo / Camera, the start of PerObjectCB / PerObjectBuffer,
// SkinningInstanceGPUInfo), so BasicRenderer binds its buffers as they are, with no copy. Everything else a module
// reads is the module's own shape.
//
// Conventions:
// - Matrices are row-major in memory and multiply row vectors: a point transforms as mul(float4(p, 1), M), and
//   world-to-clip is view * projection. HLSL declares them row_major.
// - Motion vectors are in NDC: the current position's unjittered NDC minus the previous one's (each clip position
//   divided by its w), from view * unjitteredProjection and prevView * prevUnjitteredProjection.
// - Visibility keys are 64-bit: bits 63..33 hold the depth as asuint(linear view depth) >> 1 (the order of positive
//   floats, one low bit dropped), and bits 32..0 are the host's payload. Smaller is nearer, so an InterlockedMin writes
//   the nearest. A module reads only the depth field.
namespace org::modules::scene {

inline constexpr uint32_t kSceneContractsVersion = 1;

struct Float2 {
    float x, y;
};
struct Float4 {
    float x, y, z, w;
};
// m[row][column]; rows are basis vectors (row-vector convention).
struct Float4x4 {
    float m[4][4];
};

struct ClippingPlane {
    Float4 plane;
};

// A camera, as a host's camera buffer holds it (a structured buffer of these; HLSL OrgCamera). Field for field
// BasicRenderer's CameraInfo.
struct alignas(16) Camera {
    Float4 positionWorldSpace;
    Float4x4 view;
    Float4x4 viewInverse;
    Float4x4 jitteredProjection;  // HLSL: projection
    Float4x4 projectionInverse;
    Float4x4 viewProjection;

    Float4x4 prevView;
    Float4x4 prevJitteredProjection;
    Float4x4 prevUnjitteredProjection;

    Float4x4 unjitteredProjection;

    ClippingPlane clippingPlanes[6];

    float fov;
    float aspectRatio;
    float zNear;
    float zFar;

    int32_t depthBufferArrayIndex;
    uint32_t depthResX;
    uint32_t depthResY;
    uint32_t numDepthMips;

    uint32_t isOrtho;                  // HLSL bool (4 bytes)
    Float2 uvScaleToNextPowerOfTwo;    // HLSL UVScaleToNextPowerOf2: to the next power of two, for the linear depth pyramid
    uint32_t lodResY;                  // the final presentation height, for screen-space LOD error
};
static_assert(sizeof(Camera) == 736);
static_assert(offsetof(Camera, view) == 16);
static_assert(offsetof(Camera, jitteredProjection) == 144);
static_assert(offsetof(Camera, viewProjection) == 272);
static_assert(offsetof(Camera, prevView) == 336);
static_assert(offsetof(Camera, prevUnjitteredProjection) == 464);
static_assert(offsetof(Camera, unjitteredProjection) == 528);
static_assert(offsetof(Camera, clippingPlanes) == 592);
static_assert(offsetof(Camera, fov) == 688);
static_assert(offsetof(Camera, depthBufferArrayIndex) == 704);
static_assert(offsetof(Camera, isOrtho) == 720);
static_assert(offsetof(Camera, uvScaleToNextPowerOfTwo) == 724);
static_assert(offsetof(Camera, lodResY) == 732);

// The start of a row of the host's per-instance buffer. The row stride is the host's (BasicRenderer: 208 bytes) and
// reaches the module with the binding; a module reads only this prefix.
struct InstanceTransformPrefix {
    Float4x4 model;
    Float4x4 prevModel;
};
static_assert(sizeof(InstanceTransformPrefix) == 128);
static_assert(offsetof(InstanceTransformPrefix, prevModel) == 64);

// A skinned instance's row in the host's skinning-instance buffer. Its offsets index the host's bone palette buffer,
// whose rows are BoneMatrix: row-vector inverseBind * animatedGlobal skin matrices. The palettes ping-pong: skinning
// reads transformOffsetMatrices, motion reconstruction previousTransformOffsetMatrices.
struct SkinningInstanceInfo {
    uint32_t transformOffsetMatrices = 0;
    uint32_t invBindOffsetMatrices = 0;      // CPU and debug use only
    uint32_t inverseSkinOffsetMatrices = 0;
    uint32_t boneCount = 0;
    uint32_t flags = 0;
    uint32_t pad0 = 0;
    uint32_t previousTransformOffsetMatrices = 0;
    uint32_t stableSceneId = 0;              // rejects history of a slot recycled for another placement
    uint32_t boneRemapDescriptor = 0xFFFFFFFFu;
    uint32_t boneRemapOffset = 0u;
    uint32_t sourceBoneCount = 0u;
    uint32_t skeletonLodVariant = 0u;
};
static_assert(sizeof(SkinningInstanceInfo) == 48);
static_assert(offsetof(SkinningInstanceInfo, previousTransformOffsetMatrices) == 24);

using BoneMatrix = Float4x4;
static_assert(sizeof(BoneMatrix) == 64);

// Visibility keys.
inline constexpr uint32_t kVisKeyPayloadBits = 33;
inline constexpr uint32_t kVisKeyDepthBits = 31;
static_assert(kVisKeyPayloadBits + kVisKeyDepthBits == 64);

// The key's depth field (asuint(depth) >> 1), as the shaders compare it.
inline constexpr uint32_t VisKeyDepthBits(uint64_t key) {
    return static_cast<uint32_t>(key >> kVisKeyPayloadBits);
}
inline float UnpackVisKeyDepth(uint64_t key) {
    const uint32_t bits = VisKeyDepthBits(key) << 1u;
    float depth;
    std::memcpy(&depth, &bits, sizeof(depth));
    return depth;
}
// A key holding only this depth: the payload is zero.
inline uint64_t PackVisKeyDepth(float linearDepth) {
    uint32_t bits;
    std::memcpy(&bits, &linearDepth, sizeof(bits));
    return static_cast<uint64_t>(bits >> 1u) << kVisKeyPayloadBits;
}

} // namespace org::modules::scene
