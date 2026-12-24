// Occlusion tests against an HZB that Hzb.hlsl built with the max reduction, for depth that grows with distance.
// HzbTestSphere is the fine one: the sphere's exact extent and up to 4x4 taps. HzbTest is the cheap one, for many small bounds:
// the extent of the box around the bound and four taps.
// A two-phase cull tests against last frame's HZB, then retests the first phase's rejections against one rebuilt from this
// frame's depth.
#ifndef ORG_HZB_TEST_HLSLI
#define ORG_HZB_TEST_HLSLI

#ifndef ORG_HZB_DEPTH_MARGIN
#	define ORG_HZB_DEPTH_MARGIN 1e-4
#endif

struct HzbView
{
	// The depth's camera-relative view-projection and the eye that world positions are made relative to.
	float4x4 ViewProj;
	float3 Eye;
	uint Index;       // Texture2D<float>, 0 when there is none
	uint2 BaseSize;   // mip 0's
	uint Mips;
	// The HZB covers a larger power-of-two area than the image, so image UVs must be scaled into HZB UVs. 16-bit fixed point per axis.
	float2 UvScale;
};

uint2 HzbUnpackSize(uint a_packed) { return uint2(a_packed & 0xFFFF, a_packed >> 16); }
float2 HzbUnpackUvScale(uint a_packed) { return float2(a_packed & 0xFFFF, a_packed >> 16) / 65535.0; }

// The bound's screen extent and nearest depth, in the view-projection's clip space. False when a corner is behind the near
// plane, or when the bound lies wholly outside the view, so the object is kept: the HZB says nothing about what it never saw.
// That second case happens when the view-projection is the camera that drew the HZB rather than this frame's.
bool HzbScreenExtent(float4x4 a_viewProj, float3 a_eye, float3 boundCentre, float boundRadius, out float2 uvMin, out float2 uvMax, out float nearestZ)
{
	uvMin = float2(1, 1);
	uvMax = float2(0, 0);
	nearestZ = 1;
	const precise float3 centre = boundCentre - a_eye;
	float2 ndcMin = float2(1e30, 1e30);
	float2 ndcMax = float2(-1e30, -1e30);
	float minZ = 1e30;
	[unroll] for (uint corner = 0; corner < 8; ++corner) {
		const float3 offset = float3((corner & 1) ? boundRadius : -boundRadius,
			(corner & 2) ? boundRadius : -boundRadius,
			(corner & 4) ? boundRadius : -boundRadius);
		const float4 clip = mul(a_viewProj, float4(centre + offset, 1.0));
		if (clip.w <= 1e-4)
			return false;
		const float3 ndc = clip.xyz / clip.w;
		ndcMin = min(ndcMin, ndc.xy);
		ndcMax = max(ndcMax, ndc.xy);
		minZ = min(minZ, ndc.z);
	}
	if (any(ndcMax < -1.0) || any(ndcMin > 1.0))
		return false;
	// Clip to texture space. The y axis flips: clip space y is up and texture v is down.
	uvMin = saturate(float2(ndcMin.x, -ndcMax.y) * 0.5 + 0.5);
	uvMax = saturate(float2(ndcMax.x, -ndcMin.y) * 0.5 + 0.5);
	nearestZ = minZ;
	return true;
}

// The range of dot(a_axis, p) / dot(a_w, p) over the sphere's points p, where a_axis and a_w are rows of the view-projection and
// the sphere lies wholly at positive w. The ends s are the planes a_axis - s * a_w that touch the sphere, which are the roots of
// s^2 * qa - 2 * s * qb + qc. Holds for perspective, off-centre and orthographic projections alike.
float2 HzbSphereSlopes(float4 a_axis, float4 a_w, float3 a_centre, float a_radius)
{
	const float a = dot(a_axis, float4(a_centre, 1.0));
	const float w = dot(a_w, float4(a_centre, 1.0));
	const float axisAxis = dot(a_axis.xyz, a_axis.xyz);
	const float axisW = dot(a_axis.xyz, a_w.xyz);
	const float wW = dot(a_w.xyz, a_w.xyz);
	const float reachW = a_radius * sqrt(wW);
	const float reachAxis = a_radius * sqrt(axisAxis);
	// The products of sums keep the precision that a difference of squares loses.
	const float qa = (w - reachW) * (w + reachW);
	const float qb = a * w - a_radius * a_radius * axisW;
	const float qc = (a - reachAxis) * (a + reachAxis);
	const float inner = axisAxis * qa + a * a * wW - 2.0 * a * w * axisW + a_radius * a_radius * axisW * axisW;
	const float root = a_radius * sqrt(max(inner, 0.0));
	// The root where the terms add up, then the other one from the product of both.
	const float q = qb + (qb < 0.0 ? -root : root);
	const float first = q / qa;
	const float second = q != 0.0 ? qc / q : 0.0;
	return float2(min(first, second), max(first, second));
}

// HzbScreenExtent for the sphere itself. Its nearest point lies towards the camera along the depth row, which holds for every
// projection whose depth depends on the view distance alone, so not for one with an oblique near plane.
bool HzbSphereExtent(float4x4 a_viewProj, float3 a_eye, float3 boundCentre, float boundRadius, out float2 uvMin, out float2 uvMax, out float nearestZ)
{
	uvMin = float2(1, 1);
	uvMax = float2(0, 0);
	nearestZ = 1;
	const precise float3 centre = boundCentre - a_eye;
	const float4 rowZ = a_viewProj[2], rowW = a_viewProj[3];
	if (dot(rowW, float4(centre, 1.0)) - boundRadius * length(rowW.xyz) <= 1e-4)
		return false;
	const float2 x = HzbSphereSlopes(a_viewProj[0], rowW, centre, boundRadius);
	const float2 y = HzbSphereSlopes(a_viewProj[1], rowW, centre, boundRadius);
	if (max(max(x.x, y.x), max(-x.y, -y.y)) > 1.0)
		return false;
	uvMin = saturate(float2(x.x, -y.y) * 0.5 + 0.5);
	uvMax = saturate(float2(x.y, -y.x) * 0.5 + 0.5);
	const float4 nearest = float4(centre - rowZ.xyz * (boundRadius / max(length(rowZ.xyz), 1e-20)), 1.0);
	nearestZ = dot(rowZ, nearest) / dot(rowW, nearest);
	return true;
}

// Whether the HZB was sampled, and what it held under the bound against the bound's nearest depth.
struct HzbResult
{
	bool Sampled;
	bool Occluded;
	float Farthest;
	float NearestZ;
	float2 UvMin, UvMax;  // in HZB texture space
	int Mip;
};

// A texel of the HZB at a_view.Index: a Texture2D, or a layer of a Texture2DArray.
float HzbLoad(uint a_index, bool a_array, uint a_layer, int2 a_texel, int a_mip)
{
	if (a_array) {
		Texture2DArray<float> layers = ResourceDescriptorHeap[a_index];
		return layers.Load(int4(a_texel, a_layer, a_mip));
	}
	Texture2D<float> hzb = ResourceDescriptorHeap[a_index];
	return hzb.Load(int3(a_texel, a_mip));
}

// What the taps found against the bound's nearest depth.
HzbResult HzbCompare(float a_farthest, float a_nearestZ, float2 a_uvMin, float2 a_uvMax, int a_mip)
{
	// a_nearestZ is raw clip space, but the HZB holds stored depth, which the depth pass's viewport depth range may scale. The error
	// leans toward culling and hurts flat objects on surfaces, so err toward drawing. ORG_HZB_DEPTH_MARGIN sets the margin.
	const float kDepthMargin = ORG_HZB_DEPTH_MARGIN;
	HzbResult result;
	result.Sampled = true;
	result.Occluded = a_farthest < a_nearestZ - kDepthMargin;
	result.Farthest = a_farthest;
	result.NearestZ = a_nearestZ;
	result.UvMin = a_uvMin;
	result.UvMax = a_uvMax;
	result.Mip = a_mip;
	return result;
}

// Occluded when every depth under the extent is nearer than the object's nearest point. Four corner taps at a mip coarse
// enough to cover the extent, against the nearest point of a box holding the sphere, are conservative twice over.
HzbResult HzbTest(HzbView a_view, float3 boundCentre, float boundRadius)
{
	HzbResult result = (HzbResult)0;
	// One unsigned relational compare, not `Index == 0 || Mips == 0`. AMD's RDNA2 compiler can fold Index to 0 past such an
	// early-return guard, and the taps then read heap slot 0.
	if (min(a_view.Index, a_view.Mips) < 1u)
		return result;
	float2 uvMin, uvMax;
	float nearestZ;
	if (!HzbScreenExtent(a_view.ViewProj, a_view.Eye, boundCentre, boundRadius, uvMin, uvMax, nearestZ))
		return result;
	if (nearestZ <= 0.0)
		return result;  // in front of the near plane, nothing can occlude it

	// Image UVs to HZB UVs, before anything is measured in HZB texels.
	uvMin *= a_view.UvScale;
	uvMax *= a_view.UvScale;

	const uint2 baseSize = a_view.BaseSize;
	const float2 extent = (uvMax - uvMin) * float2(baseSize);
	// A mip whose texels are at least half the extent, so four corner taps cover it.
	int mip = (int)ceil(log2(max(max(extent.x, extent.y), 1.0)));
	mip = clamp(mip, 0, (int)a_view.Mips - 1);
	const int2 mipSize = max(int2(baseSize) >> mip, int2(1, 1));
	const int2 texelMin = clamp(int2(uvMin * float2(mipSize)), int2(0, 0), mipSize - 1);
	const int2 texelMax = clamp(int2(uvMax * float2(mipSize)), int2(0, 0), mipSize - 1);

	const float farthest = max(
		max(HzbLoad(a_view.Index, false, 0, int2(texelMin.x, texelMin.y), mip), HzbLoad(a_view.Index, false, 0, int2(texelMax.x, texelMin.y), mip)),
		max(HzbLoad(a_view.Index, false, 0, int2(texelMin.x, texelMax.y), mip), HzbLoad(a_view.Index, false, 0, int2(texelMax.x, texelMax.y), mip)));

	return HzbCompare(farthest, nearestZ, uvMin, uvMax, mip);
}

// The texels of the finest mip where the extent spans at most four a side, against the sphere's nearest point.
// a_array is a literal at each call, so each keeps one kind of load.
HzbResult HzbTestSphereOf(HzbView a_view, bool a_array, uint a_layer, float3 boundCentre, float boundRadius)
{
	HzbResult result = (HzbResult)0;
	// One unsigned relational compare, as in HzbTest.
	if (min(a_view.Index, a_view.Mips) < 1u)
		return result;
	float2 uvMin, uvMax;
	float nearestZ;
	if (!HzbSphereExtent(a_view.ViewProj, a_view.Eye, boundCentre, boundRadius, uvMin, uvMax, nearestZ))
		return result;
	if (nearestZ <= 0.0)
		return result;  // in front of the near plane, nothing can occlude it

	uvMin *= a_view.UvScale;
	uvMax *= a_view.UvScale;
	const float2 baseSize = float2(a_view.BaseSize);
	// The last texel that holds a part of the image. The padding past it is far, so a bound cut off by the right or bottom edge
	// must not reach it. The packed UvScale can be a step too large, hence one step less.
	const int2 last = clamp(int2(ceil(baseSize * a_view.UvScale - baseSize / 65535.0)) - 1, int2(0, 0), int2(a_view.BaseSize) - 1);
	// A quarter texel wider, for the packed UvScale and a depth drawn with a subpixel offset the view-projection leaves out.
	const uint2 texelMin = uint2(clamp(int2(floor(uvMin * baseSize - 0.25)), int2(0, 0), last));
	const uint2 texelMax = uint2(clamp(int2(floor(uvMax * baseSize + 0.25)), int2(0, 0), last));

	const uint2 span = texelMax - texelMin;
	const uint widest = max(span.x, span.y);
	uint mip = widest > 3u ? firstbithigh(widest) - 1u : 0u;
	const uint2 crossed = (texelMax >> mip) - (texelMin >> mip);
	if (max(crossed.x, crossed.y) > 3u)
		++mip;
	mip = min(mip, a_view.Mips - 1u);
	const uint2 first = texelMin >> mip;
	const uint2 end = texelMax >> mip;
	float farthest = 0.0;
	[loop] for (uint y = first.y; y <= end.y; ++y)
		[loop] for (uint x = first.x; x <= end.x; ++x)
			farthest = max(farthest, HzbLoad(a_view.Index, a_array, a_layer, int2(x, y), int(mip)));
	return HzbCompare(farthest, nearestZ, uvMin, uvMax, int(mip));
}

HzbResult HzbTestSphere(HzbView a_view, float3 boundCentre, float boundRadius)
{
	return HzbTestSphereOf(a_view, false, 0, boundCentre, boundRadius);
}

// HzbTestSphere against layer a_layer of an array HZB (Hzb.hlsl with ORG_HZB_ARRAY), whose Index is a Texture2DArray view.
HzbResult HzbTestSphereLayer(HzbView a_view, uint a_layer, float3 boundCentre, float boundRadius)
{
	return HzbTestSphereOf(a_view, true, a_layer, boundCentre, boundRadius);
}

#endif  // ORG_HZB_TEST_HLSLI
