#pragma once

// A view's cull shape: what a GPU cull tests each bounding sphere against (shaders/ViewCull.hlsli), as plain data a host
// copies into its own constants. Plain types only, like SphereCull.h.

#include <array>
#include <cstdint>

namespace org::cpu {

/**
 * @brief The tests a view's cull applies on top of its view-projection.
 *
 * - planes: absolute planes (a, b, c, d) in world space, tested by ViewCullPlaneReject; planeMask says which are set.
 * - sphere: a world-space sphere (centre, radius) that a bound must touch, for views with a reach, such as a probe's
 *   capture radius (ViewCullSphereReject). Only with kSphere.
 * - minPixels and pixelScale: a bound whose projected radius is under minPixels is dropped (ViewCullProjectedReject).
 *   pixelScale is the projection's pixels per unit at unit distance. Only with kMinProjected.
 * - kNoNearPlane leaves the projected frustum's near plane out.
 */
struct CullShape
{
    enum Flags : std::uint32_t
    {
        kSphere = 1u << 0,
        kMinProjected = 1u << 1,
        kNoNearPlane = 1u << 2,
    };

    std::array<std::array<float, 4>, 6> planes{};
    std::uint32_t planeMask = 0;
    std::uint32_t flags = 0;
    std::array<float, 4> sphere{};
    float minPixels = 0.0f;
    float pixelScale = 0.0f;

    /** @brief Adds a reach: bounds wholly outside the sphere are dropped. */
    CullShape& WithSphere(float a_x, float a_y, float a_z, float a_radius)
    {
        sphere = { a_x, a_y, a_z, a_radius };
        flags |= kSphere;
        return *this;
    }

    /** @brief Drops bounds whose projected radius is under a_minPixels, for a projection of a_pixelScale pixels per unit at unit distance. */
    CullShape& MinProjected(float a_minPixels, float a_pixelScale)
    {
        minPixels = a_minPixels;
        pixelScale = a_pixelScale;
        flags |= kMinProjected;
        return *this;
    }

    /** @brief Adds absolute plane a_index (0-5). A sphere is inside it when ((a * x + b * y) + c * z) - d >= -r. */
    CullShape& WithPlane(std::uint32_t a_index, float a_a, float a_b, float a_c, float a_d)
    {
        planes[a_index] = { a_a, a_b, a_c, a_d };
        planeMask |= 1u << a_index;
        return *this;
    }

    bool operator==(const CullShape&) const = default;
};

} // namespace org::cpu
