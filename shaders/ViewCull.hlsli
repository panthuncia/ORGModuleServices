#ifndef ORG_SERVICES_VIEW_CULL_HLSLI
#define ORG_SERVICES_VIEW_CULL_HLSLI

// Bounding-sphere tests against a view's cull shape (ORGModuleServices/Cpu/CullShape.h on the CPU side): absolute planes,
// a projected frustum, a sphere, a paraboloid hemisphere and a least projected size. Maths only, so any cull shader can
// include it. The CPU kernels (Cpu/SphereCull.h) keep the same operation order, so callers must not let the compiler
// contract these into fused multiply-adds, and keep each `precise` the caller is asked for.

// Whether a sphere is wholly outside an absolute plane (xyz . p - w < -(radius + margin)).
bool ViewCullPlaneReject(float4 a_plane, float3 a_centre, float a_radius, float a_margin)
{
	return dot(a_plane.xyz, a_centre) - a_plane.w < -(a_radius + a_margin);
}

// Projects the bound's world AABB corner by corner, rejecting only when all eight are outside one clip plane. Tests are on
// homogeneous coordinates, so corners behind the eye still work and a bound wholly behind the camera fails the near plane.
// a_fromEye is the centre less the eye a_viewProj is relative to, computed by the caller in one precise expression so
// large terms never cancel in float. a_nearPlane false leaves the near plane out.
bool ViewCullCornersReject(float4x4 a_viewProj, float3 a_fromEye, float a_radius, bool a_nearPlane)
{
	float4 planes = float4(1, 1, 1, 1);  // all-corners-outside accumulators for -x, +x, -y, +y
	float2 depthPlanes = float2(1, 1);   // near, far
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		const float3 offset = float3((corner & 1) ? a_radius : -a_radius,
			(corner & 2) ? a_radius : -a_radius,
			(corner & 4) ? a_radius : -a_radius);
		const float4 clip = mul(a_viewProj, float4(a_fromEye + offset, 1.0));
		planes.x *= (clip.x < -clip.w) ? 1 : 0;
		planes.y *= (clip.x > clip.w) ? 1 : 0;
		planes.z *= (clip.y < -clip.w) ? 1 : 0;
		planes.w *= (clip.y > clip.w) ? 1 : 0;
		depthPlanes.x *= (clip.z < 0 && a_nearPlane) ? 1 : 0;
		depthPlanes.y *= (clip.z > clip.w) ? 1 : 0;
	}
	return any(planes != 0) || any(depthPlanes != 0);
}

// The sphere test against the frustum's normalised planes from a_viewProj's rows (Gribb-Hartmann). a_fromEye as for
// ViewCullCornersReject. a_noNearPlane leaves the near plane out. True when the sphere touches the frustum.
bool ViewCullSphereInFrustum(float4x4 a_viewProj, float3 a_fromEye, float a_radius, bool a_noNearPlane)
{
	const float4 r0 = a_viewProj[0], r1 = a_viewProj[1], r2 = a_viewProj[2], r3 = a_viewProj[3];
	float4 planes[6] = { r3 + r0, r3 - r0, r3 + r1, r3 - r1, r2, r3 - r2 };
	[unroll] for (uint p = 0; p < 6; ++p) {
		if (p == 4 && a_noNearPlane)
			continue;
		const float length = sqrt(dot(planes[p].xyz, planes[p].xyz));
		if (length <= 0.0f)
			continue;
		if ((dot(planes[p].xyz, a_fromEye) + planes[p].w) / length < -a_radius)
			return false;
	}
	return true;
}

// A paraboloid hemisphere's test, as the engine's parabolic culling process does: bit 0 when the bound may be in the front
// hemisphere, bit 1 in the back one (only with a_bothSides). 0 when it is outside the light's sphere.
uint ViewCullParabolicMask(float4 a_bound, float4 a_sphere, float4 a_plane, bool a_bothSides)
{
	const precise float3 delta = a_bound.xyz - a_sphere.xyz;
	const precise float distance = sqrt((delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z);
	const precise float outside = (distance - a_bound.w) - a_sphere.w;
	if (!(outside < 0.0f))
		return 0;
	const precise float side = ((a_bound.y * a_plane.y + a_bound.x * a_plane.x) + a_bound.z * a_plane.z) - a_plane.w;
	if (side - a_bound.w < 0.0f)
		return a_bothSides ? 3u : 1u;
	return side > 0.0f ? 1u : (a_bothSides ? 2u : 0u);
}

// Whether a bound is wholly outside a cull sphere (a_sphere.w its radius). Same distance order as ViewCullParabolicMask.
bool ViewCullSphereReject(float4 a_sphere, float3 a_centre, float a_radius)
{
	const precise float3 delta = a_centre - a_sphere.xyz;
	const precise float distance = sqrt((delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z);
	return !((distance - a_radius) - a_sphere.w < 0.0f);
}

// Whether a bound projects smaller than a least size. a_scale is the projection's scale in pixels per unit at unit
// distance (half the viewport height times the projection's y scale). A bound that contains the eye always passes.
bool ViewCullProjectedReject(float3 a_fromEye, float a_radius, float a_scale, float a_minPixels)
{
	const precise float distance = sqrt((a_fromEye.x * a_fromEye.x + a_fromEye.y * a_fromEye.y) + a_fromEye.z * a_fromEye.z);
	return distance > a_radius && a_radius * a_scale < a_minPixels * distance;
}

#endif  // ORG_SERVICES_VIEW_CULL_HLSLI
