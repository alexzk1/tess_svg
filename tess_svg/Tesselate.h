//
// Created by alex on 7/14/15.
//

#ifndef TESSVG_TESSELACT_H
#define TESSVG_TESSELACT_H

#include "GlDefs.h"

#include <cstdint>

/**
 * @brief Geomtry generation mode.
 */
enum class TessMode : std::uint8_t {
    /// @brief Full triangulation.
    Triangles,
    /// @brief Contour only (for example collisions).
    Contours,
};

/// @brief Final step which combines multiply polylines of 1 object (Loops) into single outer
/// polygon of this 1 object (physical / collision shape).
/// @note Internal holes are stitched into the outer boundary with zero-width bridges: each hole is
/// connected to its solid ring by a slit traversed out and back, so the result stays one continuous
/// vertex array (weakly simple - the boundary touches itself along each slit) with no topological
/// discontinuities for downstream physics/rendering engines. Because the two bridge traversals
/// cancel exactly in every Green's-theorem integral, the stitched loop keeps the exact area,
/// centroid and second moment of the holed shape - mass and center-of-mass computed downstream from
/// the vertex array (e.g. shoelace formulas) stay correct instead of treating holes as solid.
class Tesselate
{
  public:
  private:
    Polyline tlist;

  public:
    /// @brief Combine polylines into outer polygon.
    /// @param src_polyline 1 or more polylines which represent 1(sub)-object.
    /// @param mode TessMode of output.
    /// @returns Single Polyline which is bounding polygon (physical / collision shape).
    [[nodiscard]]
    const Polyline &process(const Loops &src_polylines, TessMode mode);
    [[nodiscard]]
    const Polyline &getTesselated() const;
};

#endif // TESSVG_TESSELACT_H
