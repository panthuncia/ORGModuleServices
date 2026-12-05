// Scene data shapes a host and its modules agree on (HLSL side of ORGModuleServices/Modules/SceneContracts.h, which
// documents the conventions and asserts the layouts). Version ORG_SCENE_CONTRACTS_VERSION.
// - Matrices are row_major and multiply row vectors: mul(float4(p, 1), M); world-to-clip is view then projection.
// - Motion vectors: the current position's unjittered NDC minus the previous one's (OrgMotionVector).
// - Visibility keys: 64-bit, bits 63..33 hold asuint(linear view depth) >> 1, bits 32..0 the host's payload.
// The names carry an Org prefix so a shader can include this beside a host's own declarations of the same layouts.
#ifndef ORG_SCENE_CONTRACTS_HLSLI
#define ORG_SCENE_CONTRACTS_HLSLI

#define ORG_SCENE_CONTRACTS_VERSION 1

struct OrgClippingPlane {
    float4 plane;
};

// A camera, as a host's camera buffer holds it (StructuredBuffer<OrgCamera>). 736 bytes.
struct OrgCamera {
    float4 positionWorldSpace;
    row_major matrix view;
    row_major matrix viewInverse;
    row_major matrix projection;  // jittered
    row_major matrix projectionInverse;
    row_major matrix viewProjection;

    row_major matrix prevView;
    row_major matrix prevJitteredProjection;
    row_major matrix prevUnjitteredProjection;

    row_major matrix unjitteredProjection;

    OrgClippingPlane clippingPlanes[6];

    float fov;
    float aspectRatio;
    float zNear;
    float zFar;

    int depthBufferArrayIndex;
    uint depthResX;
    uint depthResY;
    uint numDepthMips;

    bool isOrtho;
    float2 UVScaleToNextPowerOf2;
    uint lodResY;
};

// The start of a row of the host's per-instance buffer. The row stride is the host's and reaches the module with the
// binding, so a module reads the prefix from a raw view of the buffer (OrgLoadInstanceTransform), or declares the host's
// full row when it knows it.
struct OrgInstanceTransform {
    row_major float4x4 model;
    row_major float4x4 prevModel;
};

static const uint ORG_INSTANCE_TRANSFORM_PREFIX_BYTES = 128u;

float4x4 OrgLoadRowMajorMatrix(ByteAddressBuffer buffer, uint byteOffset)
{
    return float4x4(
        asfloat(buffer.Load4(byteOffset)),
        asfloat(buffer.Load4(byteOffset + 16u)),
        asfloat(buffer.Load4(byteOffset + 32u)),
        asfloat(buffer.Load4(byteOffset + 48u)));
}

OrgInstanceTransform OrgLoadInstanceTransform(ByteAddressBuffer rows, uint row, uint rowStrideBytes)
{
    const uint offset = row * rowStrideBytes;
    OrgInstanceTransform transform;
    transform.model = OrgLoadRowMajorMatrix(rows, offset);
    transform.prevModel = OrgLoadRowMajorMatrix(rows, offset + 64u);
    return transform;
}

// A skinned instance's row in the host's skinning-instance buffer. Its offsets index the bone palette buffer
// (StructuredBuffer<OrgBoneMatrix>: row-vector inverseBind * animatedGlobal). Skinning reads transformOffsetMatrices,
// motion reconstruction previousTransformOffsetMatrices (the palettes ping-pong). 48 bytes.
struct OrgSkinningInstanceInfo {
    uint transformOffsetMatrices;
    uint invBindOffsetMatrices;
    uint inverseSkinOffsetMatrices;
    uint boneCount;
    uint flags;
    uint pad0;
    uint previousTransformOffsetMatrices;
    uint stableSceneId;
    uint boneRemapDescriptor;
    uint boneRemapOffset;
    uint sourceBoneCount;
    uint skeletonLodVariant;
};

typedef row_major float4x4 OrgBoneMatrix;

// Motion vector from the two unjittered clip positions: view * unjitteredProjection now, prevView *
// prevUnjitteredProjection then.
float2 OrgMotionVector(float4 clipCurrentUnjittered, float4 clipPreviousUnjittered)
{
    return clipCurrentUnjittered.xy / clipCurrentUnjittered.w - clipPreviousUnjittered.xy / clipPreviousUnjittered.w;
}

static const uint ORG_VIS_KEY_PAYLOAD_BITS = 33u;

// The key's depth field, asuint(depth) >> 1, as keys compare.
uint OrgVisKeyDepthBits(uint64_t key)
{
    return (uint)(key >> ORG_VIS_KEY_PAYLOAD_BITS);
}

float OrgUnpackVisKeyDepth(uint64_t key)
{
    return asfloat(OrgVisKeyDepthBits(key) << 1u);
}

// A key holding only this depth: the payload is zero.
uint64_t OrgPackVisKeyDepth(float linearDepth)
{
    return ((uint64_t)(asuint(linearDepth) >> 1u)) << ORG_VIS_KEY_PAYLOAD_BITS;
}

#endif // ORG_SCENE_CONTRACTS_HLSLI
