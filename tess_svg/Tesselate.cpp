//
// Created by alex on 7/14/15.
//

#include "Tesselate.h"

#include "GlDefs.h"
#include "callbacks.h"
#include "murmur.hpp"
#include "tess_svg/GlDefs.h"

#include <GL/gl.h>
#include <GL/glu.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
constexpr double kGeoEps = 1e-9;

bool samePoint(const GlVertex &a, const GlVertex &b)
{
    return std::abs(a.x() - b.x()) < kGeoEps && std::abs(a.y() - b.y()) < kGeoEps;
}

double dist2(const GlVertex &a, const GlVertex &b)
{
    const double dx = a.x() - b.x();
    const double dy = a.y() - b.y();
    return dx * dx + dy * dy;
}

/// @brief Signed area of a closed ring (shoelace / Green's theorem). Positive for CCW rings.
double signedRingArea(const Polyline &ring)
{
    double area = 0.0;
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto &p1 = ring[i];
        const auto &p2 = ring[(i + 1) % n];
        area += p1.x() * p2.y() - p2.x() * p1.y();
    }
    return area / 2.0;
}

int orientation(const GlVertex &a, const GlVertex &b, const GlVertex &c)
{
    const double v = (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
    if (v > kGeoEps)
    {
        return 1;
    }
    if (v < -kGeoEps)
    {
        return -1;
    }
    return 0;
}

/// @brief True if two segments cross strictly. Touching at endpoints or collinear overlap is not
/// a crossing.
bool segmentsProperlyCross(const GlVertex &a1, const GlVertex &a2, const GlVertex &b1,
                           const GlVertex &b2)
{
    const int o1 = orientation(a1, a2, b1);
    const int o2 = orientation(a1, a2, b2);
    const int o3 = orientation(b1, b2, a1);
    const int o4 = orientation(b1, b2, a2);
    return o1 != 0 && o2 != 0 && o3 != 0 && o4 != 0 && o1 != o2 && o3 != o4;
}

/// @brief 2D grid cell coordinate used as the key of the spatial-hash grids below. The two
/// components are hashed as separate fields (never packed or shifted together), so no
/// sign/overflow bit-pattern pitfalls can arise.
struct GridCellKey
{
    std::int32_t x = 0;
    std::int32_t y = 0;

    auto operator<=>(const GridCellKey &) const noexcept = default;
};

/// @brief Murmur hash of a cell key over its two coordinate fields. A real mixer is required
/// because std::hash on integers is the identity in common standard libraries: without mixing,
/// all cells of one grid row would land in the same unordered_map bucket and every lookup would
/// degrade into a chain walk - and bridge traversals follow exactly those rows.
struct GridCellHash
{
    std::size_t operator()(const GridCellKey &key) const noexcept
    {
        hashing::MurmurHasher hasher{0x9e3779b9};
        hasher.addField(key.x);
        hasher.addField(key.y);
        return hasher.finalize();
    }
};

/// @brief Cell index of a world coordinate for the given cell size (floor, so negative coords
/// and exact boundary hits are handled consistently between insertion and query).
std::int32_t gridCellIndex(double coordinate, double cellSize)
{
    return static_cast<std::int32_t>(std::floor(coordinate / cellSize));
}

/// @brief Uniform spatial hash over the edges of all rings, accelerating three queries that the
/// hole-stitching algorithm makes per ring pair or per candidate bridge: strict containment of one
/// ring in another (nesting depth), boundary tests, and bridge-blocking. Each query costs O(edges
/// near the query) instead of O(total ring vertices).
///
/// The predicates are exactly the ones the former brute-force scans implemented:
/// - bridgeIsBlocked: a bridge is blocked iff it properly crosses some ring edge, except edges
///   incident to the bridge's own endpoints (those merely share an endpoint with the bridge);
///   queries walk only the cells the bridge segment passes through (Amanatides-Woo traversal), so
///   a proper crossing - whose intersection point lies on both segments, hence inside the edge's
///   closed bbox and inside a visited cell - is always tested.
/// - pointOnRing / ringContains: boundary and crossing-number tests restricted to the edges stored
///   in (or crossed by) the relevant cells; edges are inserted into every cell their closed
///   bounding box touches, so no containing/crossing edge is missed.
class EdgeGrid
{
  public:
    explicit EdgeGrid(const std::vector<Polyline> &rings) :
        rings_(&rings)
    {
        build();
    }

    /// @brief True if segment a-b properly crosses any ring edge except edges incident to a or b.
    [[nodiscard]]
    bool isBlocked(const GlVertex &a, const GlVertex &b) const
    {
        if (cells_.empty()) [[unlikely]]
        {
            return false; // No geometry: nothing can cross it.
        }
        const double dx = b.x() - a.x();
        const double dy = b.y() - a.y();
        std::int32_t cx = gridCellIndex(a.x(), cellSize_);
        std::int32_t cy = gridCellIndex(a.y(), cellSize_);
        const std::int32_t targetX = gridCellIndex(b.x(), cellSize_);
        const std::int32_t targetY = gridCellIndex(b.y(), cellSize_);
        const int stepX = (dx >= 0.0) ? 1 : -1;
        const int stepY = (dy >= 0.0) ? 1 : -1;
        const double invDX = (std::fabs(dx) > 0.0) ? cellSize_ / std::fabs(dx)
                                                   : std::numeric_limits<double>::infinity();
        const double invDY = (std::fabs(dy) > 0.0) ? cellSize_ / std::fabs(dy)
                                                   : std::numeric_limits<double>::infinity();
        // Parametric t in [0, ~1] along a->b where the segment crosses the next grid line per axis.
        double tMaxX = (std::fabs(dx) > 0.0) ? ((dx > 0.0 ? (cx + 1) : cx) * cellSize_ - a.x()) / dx
                                             : std::numeric_limits<double>::infinity();
        double tMaxY = (std::fabs(dy) > 0.0) ? ((dy > 0.0 ? (cy + 1) : cy) * cellSize_ - a.y()) / dy
                                             : std::numeric_limits<double>::infinity();
        while (true)
        {
            if (testCell(cx, cy, a, b)) [[unlikely]]
            {
                return true;
            }
            if (cx == targetX && cy == targetY)
            {
                break;
            }
            // Step the axis with the earlier crossing, but never an axis that already reached its
            // target cell (stepping it would overshoot and skip cells).
            if (cx != targetX && cy != targetY)
            {
                if (tMaxX < tMaxY)
                {
                    cx += stepX;
                    tMaxX += invDX;
                }
                else
                {
                    cy += stepY;
                    tMaxY += invDY;
                }
            }
            else if (cx != targetX)
            {
                cx += stepX;
                tMaxX += invDX;
            }
            else
            {
                cy += stepY;
                tMaxY += invDY;
            }
        }
        return false;
    }

    /// @brief True if p lies exactly on the boundary of ring `ringIndex` - the former pointOnRing
    /// predicate (collinear with an edge and inside its bbox expanded by kGeoEps). Tests the edges
    /// stored in the cells within boundaryRadius_ of p's cell: an edge passing that test has its
    /// closest-bbox-point to p within kGeoEps, and that point's cell - where the edge is stored -
    /// lies within boundaryRadius_ cells of p's cell. No false negatives.
    bool pointOnRingBoundary(std::size_t ringIndex, const GlVertex &p)
    {
        const std::int32_t cx = gridCellIndex(p.x(), cellSize_);
        const std::int32_t cy = gridCellIndex(p.y(), cellSize_);
        for (std::int32_t dx = -boundaryRadius_; dx <= boundaryRadius_; ++dx)
        {
            for (std::int32_t dy = -boundaryRadius_; dy <= boundaryRadius_; ++dy)
            {
                const auto it = cells_.find(GridCellKey{cx + dx, cy + dy});
                if (it == cells_.end())
                {
                    continue;
                }
                for (const auto &edge : it->second)
                {
                    if (edge.ringIndex != ringIndex)
                    {
                        continue;
                    }
                    const Polyline &ring = (*rings_)[edge.ringIndex];
                    const std::size_t n = ring.size();
                    const auto &a = ring[edge.edgeIndex];
                    const auto &b = ring[(edge.edgeIndex + 1) % n];
                    if (orientation(a, b, p) != 0)
                    {
                        continue;
                    }
                    if (p.x() >= std::min(a.x(), b.x()) - kGeoEps
                        && p.x() <= std::max(a.x(), b.x()) + kGeoEps
                        && p.y() >= std::min(a.y(), b.y()) - kGeoEps
                        && p.y() <= std::max(a.y(), b.y()) + kGeoEps)
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    /// @brief Crossing-number inside test against ring `ringIndex`, replicating the former
    /// ringContains predicate exactly (ray towards +X, half-open on y). Candidates come from the
    /// grid row at p's height, from one cell left of p's cell to the world bbox edge: every edge
    /// crossing the half-line crosses it at a point lying on the edge's closed bbox and on the
    /// ray, hence stored in a scanned cell (the left slack covers the predicate's floating-point
    /// crossing x rounding a hair past an edge's bbox). Per-query stamps dedup edges stored in
    /// several cells of the row (a duplicate would flip the parity).
    bool rayContains(std::size_t ringIndex, const GlVertex &p)
    {
        if (++stampCounter_ == 0) [[unlikely]]
        {
            // Stamp wrap-around: clear instead of risking false "already seen" matches.
            std::fill(edgeStamps_.begin(), edgeStamps_.end(), 0u);
        }
        const std::size_t start = ringStart_[ringIndex];
        const std::int32_t cy = gridCellIndex(p.y(), cellSize_);
        std::size_t crossings = 0;
        for (std::int32_t cx = gridCellIndex(p.x(), cellSize_) - 1; cx <= maxCellX_; ++cx)
        {
            const auto it = cells_.find(GridCellKey{cx, cy});
            if (it == cells_.end())
            {
                continue;
            }
            for (const auto &edge : it->second)
            {
                if (edge.ringIndex != ringIndex)
                {
                    continue;
                }
                const std::uint32_t globalId = static_cast<std::uint32_t>(start + edge.edgeIndex);
                if (edgeStamps_[globalId] == stampCounter_)
                {
                    continue; // already counted from another cell of this row
                }
                edgeStamps_[globalId] = stampCounter_;
                const Polyline &ring = (*rings_)[edge.ringIndex];
                const std::size_t n = ring.size();
                const auto &pi = ring[edge.edgeIndex];
                const auto &pj = ring[(edge.edgeIndex + 1) % n];
                if ((pi.y() > p.y()) != (pj.y() > p.y())
                    && p.x() < (pj.x() - pi.x()) * (p.y() - pi.y()) / (pj.y() - pi.y()) + pi.x())
                {
                    ++crossings;
                }
            }
        }
        return (crossings % 2) == 1;
    }

  private:
    struct StoredEdge
    {
        std::uint32_t ringIndex;
        std::uint32_t edgeIndex;
    };

    /// @brief True if any edge stored in one cell properly crosses the segment a-b (same skips
    /// and same crossing predicate as the former brute-force scan).
    [[nodiscard]]
    bool testCell(std::int32_t cx, std::int32_t cy, const GlVertex &a, const GlVertex &b) const
    {
        const auto it = cells_.find(GridCellKey{cx, cy});
        if (it == cells_.end())
        {
            return false;
        }
        for (const auto &edge : it->second)
        {
            const Polyline &ring = (*rings_)[edge.ringIndex];
            const std::size_t n = ring.size();
            const auto &p = ring[edge.edgeIndex];
            const auto &q = ring[(edge.edgeIndex + 1) % n];
            if (samePoint(p, a) || samePoint(p, b) || samePoint(q, a) || samePoint(q, b))
            {
                continue; // edges incident to a bridge endpoint are allowed to touch it
            }
            if (segmentsProperlyCross(a, b, p, q))
            {
                return true;
            }
        }
        return false;
    }

    void build()
    {
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        std::size_t totalEdges = 0;
        for (const auto &ring : *rings_)
        {
            totalEdges += ring.size();
            for (const auto &v : ring)
            {
                minX = std::min(minX, v.x());
                minY = std::min(minY, v.y());
                maxX = std::max(maxX, v.x());
                maxY = std::max(maxY, v.y());
            }
        }
        if (totalEdges == 0)
        {
            cellSize_ = 1.0;
            return;
        }
        // ~sqrt(totalEdges) cells across the longest axis keeps the average occupancy O(1).
        const std::size_t cellsAcross =
          std::clamp(static_cast<std::size_t>(std::sqrt(static_cast<double>(totalEdges))),
                     static_cast<std::size_t>(16), static_cast<std::size_t>(4096));
        const double span = std::max(maxX - minX, maxY - minY);
        cellSize_ = (span > 0.0) ? span / static_cast<double>(cellsAcross) : 1.0;
        // Cells within this radius of a query point can hold an edge whose kGeoEps-expanded bbox
        // contains the query point (kGeoEps is far below any cell size that survives the
        // degenerate-ring filter, so this stays 1 in practice - the formula keeps it exact).
        boundaryRadius_ = std::max<std::int32_t>(
          1, static_cast<std::int32_t>(std::ceil(std::min(kGeoEps / cellSize_, 1.0e6))));

        for (std::size_t r = 0; r < rings_->size(); ++r)
        {
            const Polyline &ring = (*rings_)[r];
            const std::size_t n = ring.size();
            ringStart_.push_back(static_cast<std::uint32_t>(edgeCount_));
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto &p = ring[i];
                const auto &q = ring[(i + 1) % n];
                const std::int32_t cx0 = gridCellIndex(std::min(p.x(), q.x()), cellSize_);
                const std::int32_t cx1 = gridCellIndex(std::max(p.x(), q.x()), cellSize_);
                const std::int32_t cy0 = gridCellIndex(std::min(p.y(), q.y()), cellSize_);
                const std::int32_t cy1 = gridCellIndex(std::max(p.y(), q.y()), cellSize_);
                maxCellX_ = std::max(maxCellX_, cx1);
                for (std::int32_t cx = cx0; cx <= cx1; ++cx)
                {
                    for (std::int32_t cy = cy0; cy <= cy1; ++cy)
                    {
                        cells_[GridCellKey{cx, cy}].push_back(
                          StoredEdge{static_cast<std::uint32_t>(r), static_cast<std::uint32_t>(i)});
                    }
                }
                ++edgeCount_;
            }
        }
        edgeStamps_.assign(edgeCount_, 0u);
    }

    std::unordered_map<GridCellKey, std::vector<StoredEdge>, GridCellHash> cells_;
    double cellSize_ = 1.0;
    const std::vector<Polyline> *rings_ = nullptr;
    std::vector<std::uint32_t> ringStart_;  // global edge id of each ring's first edge
    std::vector<std::uint32_t> edgeStamps_; // per-edge visit stamps for rayContains dedup
    std::uint32_t stampCounter_ = 0u;
    std::int32_t maxCellX_ = std::numeric_limits<std::int32_t>::lowest();
    std::size_t edgeCount_ = 0;
    std::int32_t boundaryRadius_ = 1;
};

/// @brief Uniform spatial hash over the vertices of ONE ring, used to visit that ring's vertices
/// around a query point Chebyshev-cell-ring by Chebyshev-cell-ring, each ring's candidates in
/// ascending (squared distance, index) order - the outward nearest-candidate walk the
/// hole-bridging search needs. Every vertex in ring r >= 1 is farther than (r - 1) * cellSize
/// from the query point's cell, which gives the caller a safe stopping bound once the best
/// candidate distance is known.
class VertexGrid
{
  public:
    explicit VertexGrid(const Polyline &ring) :
        ring_(&ring)
    {
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        for (const auto &v : ring)
        {
            minX = std::min(minX, v.x());
            minY = std::min(minY, v.y());
            maxX = std::max(maxX, v.x());
            maxY = std::max(maxY, v.y());
        }
        const std::size_t total = ring.size();
        // Cells hold ~9 vertices on average (sqrt(total)/3 across the longest axis): coarse enough
        // that the outward walk from an interior hole vertex reaches the ring within a few cell
        // rings, fine enough that a gathered candidate ring stays cheap to sort and test.
        const std::size_t cellsAcross =
          std::clamp(static_cast<std::size_t>(std::sqrt(static_cast<double>(total)) / 3.0),
                     static_cast<std::size_t>(4), static_cast<std::size_t>(4096));
        const double span = std::max(maxX - minX, maxY - minY);
        cellSize_ = (total > 0 && span > 0.0) ? span / static_cast<double>(cellsAcross) : 1.0;

        for (std::size_t i = 0; i < total; ++i)
        {
            const std::int32_t cx = gridCellIndex(ring[i].x(), cellSize_);
            const std::int32_t cy = gridCellIndex(ring[i].y(), cellSize_);
            cells_[GridCellKey{cx, cy}].push_back(static_cast<std::uint32_t>(i));
            minCx_ = std::min(minCx_, cx);
            maxCx_ = std::max(maxCx_, cx);
            minCy_ = std::min(minCy_, cy);
            maxCy_ = std::max(maxCy_, cy);
        }
    }

    [[nodiscard]]
    double cellSize() const
    {
        return cellSize_;
    }

    [[nodiscard]]
    std::int32_t cellX(const GlVertex &p) const
    {
        return gridCellIndex(p.x(), cellSize_);
    }

    [[nodiscard]]
    std::int32_t cellY(const GlVertex &p) const
    {
        return gridCellIndex(p.y(), cellSize_);
    }

    /// @brief Largest Chebyshev cell ring around (cx, cy) that can still hold a vertex of this
    /// ring (vertices only exist in cells within the recorded bounds).
    [[nodiscard]]
    std::size_t maxRing(std::int32_t cx, std::int32_t cy) const
    {
        return std::max({static_cast<std::size_t>(std::abs(cx - minCx_)),
                         static_cast<std::size_t>(std::abs(cx - maxCx_)),
                         static_cast<std::size_t>(std::abs(cy - minCy_)),
                         static_cast<std::size_t>(std::abs(cy - maxCy_))});
    }

    /// @brief Appends (squared distance to p, vertex index) for every vertex in the Chebyshev
    /// cell ring `ring` around cell (cx, cy), sorted ascending by (distance, index) - the exact
    /// order the brute-force scan used, so callers can stop at the first candidate that wins.
    void gatherChebyshevRing(std::int32_t cx, std::int32_t cy, std::size_t ring, const GlVertex &p,
                             std::vector<std::pair<double, std::size_t>> &out) const
    {
        out.clear();
        const auto collectCell = [&](std::int32_t x, std::int32_t y) {
            const auto it = cells_.find(GridCellKey{x, y});
            if (it == cells_.end())
            {
                return;
            }
            for (const std::uint32_t index : it->second)
            {
                out.emplace_back(dist2(p, (*ring_)[index]), static_cast<std::size_t>(index));
            }
        };
        if (ring == 0)
        {
            collectCell(cx, cy);
        }
        else
        {
            const auto ir = static_cast<std::int32_t>(ring);
            for (std::int32_t dx = -ir; dx <= ir; ++dx)
            {
                if (std::abs(dx) == ir)
                {
                    for (std::int32_t dy = -ir; dy <= ir; ++dy)
                    {
                        collectCell(cx + dx, cy + dy);
                    }
                }
                else
                {
                    collectCell(cx + dx, cy - ir);
                    collectCell(cx + dx, cy + ir);
                }
            }
        }
        std::sort(out.begin(), out.end());
    }

    std::unordered_map<GridCellKey, std::vector<std::uint32_t>, GridCellHash> cells_;
    double cellSize_ = 1.0;
    std::int32_t minCx_ = std::numeric_limits<std::int32_t>::max();
    std::int32_t maxCx_ = std::numeric_limits<std::int32_t>::lowest();
    std::int32_t minCy_ = std::numeric_limits<std::int32_t>::max();
    std::int32_t maxCy_ = std::numeric_limits<std::int32_t>::lowest();
    const Polyline *ring_ = nullptr;
};

/// @brief Stitches hole rings into their containing solid rings with zero-width bridges.
///
/// Each hole is connected to its solid ring by a slit that is traversed twice in opposite
/// directions (out along the bridge, around the hole, back along the same bridge). The two
/// traversals contribute exactly zero to every Green's-theorem integral, so the stitched single
/// loop keeps the exact area, centroid and second moment of the holed shape - while remaining one
/// continuous vertex array (weakly simple: the boundary touches itself along the slit).
///
/// Nesting is resolved by containment depth: a ring contained in an even number of other rings is
/// solid, in an odd number it is a void. Every void is bridged into its smallest containing solid
/// ring, which also supports solids nested inside holes (islands).
Polyline stitchHolesIntoSolids(std::vector<Polyline> rings)
{
    // 1. Drop degenerate rings (too few vertices or no enclosed area).
    std::vector<Polyline> valid;
    valid.reserve(rings.size());
    for (auto &ring : rings)
    {
        if (ring.size() >= 3 && std::abs(signedRingArea(ring)) > kGeoEps)
        {
            valid.push_back(std::move(ring));
        }
    }
    if (valid.empty())
    {
        return {};
    }
    if (valid.size() == 1)
    {
        return valid.front(); // no holes, nothing to stitch
    }

    // 2. Ring order: largest enclosed area first.
    std::vector<std::size_t> order(valid.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return std::abs(signedRingArea(valid[a])) > std::abs(signedRingArea(valid[b]));
    });

    // 3. Nesting depth = number of rings strictly containing this ring. Strict containment (no
    // vertex on the container's boundary) keeps self-intersection artifacts - rings that share a
    // crossing point - out of the hole classification. The pairwise results are cached: step 4
    // re-queries exactly these pairs (hole -> smallest containing solid).
    const std::size_t ringCount = valid.size();
    EdgeGrid edgeGrid{valid};

    // Per-ring vertex bounding boxes, for the O(1) necessary condition inside strictlyInside.
    struct BBox
    {
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
    };
    std::vector<BBox> bboxes(ringCount);
    for (std::size_t r = 0; r < ringCount; ++r)
    {
        for (const auto &v : valid[r])
        {
            bboxes[r].minX = std::min(bboxes[r].minX, v.x());
            bboxes[r].minY = std::min(bboxes[r].minY, v.y());
            bboxes[r].maxX = std::max(bboxes[r].maxX, v.x());
            bboxes[r].maxY = std::max(bboxes[r].maxY, v.y());
        }
    }

    // The former ringIsStrictlyInside predicate, exactly, accelerated by the edge grid: every
    // vertex of inner must lie strictly inside outer (none on its boundary). The bbox test is an
    // exact necessary condition - a vertex strictly inside outer lies within outer's vertex
    // bounding box - so a pair it rejects is a pair the per-vertex loop would reject as well.
    const auto strictlyInside = [&](const std::size_t innerIdx, const std::size_t outerIdx) {
        const BBox &bi = bboxes[innerIdx];
        const BBox &bo = bboxes[outerIdx];
        if (bi.minX < bo.minX || bi.maxX > bo.maxX || bi.minY < bo.minY || bi.maxY > bo.maxY)
        {
            return false;
        }
        for (const auto &v : valid[innerIdx])
        {
            if (edgeGrid.pointOnRingBoundary(outerIdx, v) || !edgeGrid.rayContains(outerIdx, v))
            {
                return false;
            }
        }
        return true;
    };

    std::vector<int> depth(ringCount, 0);
    std::vector<std::uint8_t> strictlyContains(ringCount * ringCount, 0);
    for (std::size_t i = 0; i < ringCount; ++i)
    {
        for (std::size_t j = 0; j < ringCount; ++j)
        {
            if (i == j)
            {
                continue;
            }
            const bool inside = strictlyInside(i, j);
            strictlyContains[i * ringCount + j] = inside ? 1u : 0u;
            if (inside)
            {
                ++depth[i];
            }
        }
    }

    std::vector<std::size_t> solids; // even depth, in descending area order
    std::vector<std::size_t> holes;  // odd depth
    for (const std::size_t i : order)
    {
        if (depth[i] % 2 == 0)
        {
            solids.push_back(i);
        }
    }
    for (std::size_t i = 0; i < valid.size(); ++i)
    {
        if (depth[i] % 2 != 0)
        {
            holes.push_back(i);
        }
    }

    // 4. Assign each hole to its smallest containing solid ring.
    std::vector<std::vector<std::size_t>> holesOf(valid.size());
    for (const std::size_t h : holes)
    {
        std::size_t best = std::numeric_limits<std::size_t>::max();
        double bestArea = std::numeric_limits<double>::max();
        for (const std::size_t s : solids)
        {
            const double area = std::abs(signedRingArea(valid[s]));
            if (area < bestArea && strictlyContains[h * ringCount + s] != 0u)
            {
                best = s;
                bestArea = area;
            }
        }
        if (best != std::numeric_limits<std::size_t>::max())
        {
            holesOf[best].push_back(h);
        }
        // Uncontainable odd-depth rings cannot appear from well-formed union output; they are
        // dropped rather than leaked as disconnected fragments.
    }

    // 5. Bridge every hole into its solid ring.
    //
    // The candidate search is spatially accelerated, yet it picks exactly the pair the former
    // brute-force scan picked: per hole vertex j, the nearest solid vertex k whose bridge is
    // unblocked (ties by smallest k); across j, the smallest j achieving the global minimum wins
    // ties; if no unblocked pair exists at all, the globally nearest pair is the fallback (same
    // tie rules). Blocking queries go through an edge grid instead of scanning every ring edge,
    // and the vertex-grid walk visits candidates outward from each hole vertex and stops as soon
    // as no unseen cell could hold a better one, so each hole vertex tests only the bridges that
    // could still win instead of all solid vertices.
    Polyline result;
    for (const std::size_t s : solids)
    {
        Polyline loop = valid[s];
        if (!holesOf[s].empty())
        {
            const VertexGrid solidVertices{valid[s]};
            // Reused scratch buffer for one candidate ring (gathered, then sorted).
            std::vector<std::pair<double, std::size_t>> candidates;
            for (const std::size_t h : holesOf[s])
            {
                const Polyline &hole = valid[h];

                // Candidate anchors: v on the hole, w on this solid's original ring. Prefer the
                // shortest pair whose bridge does not cross any other geometry.
                //
                // Hole vertices are visited in ascending lower-bound order of their anchor
                // distance (squared point-to-solid-bbox distance): cheap vertices run first, so
                // the best bridge distance is known early and every later vertex can stop its
                // outward walk as soon as it leaves that radius. The order is a pure speed
                // heuristic - selection below is by (distance, original vertex index), which is
                // what the former ascending-j scan produced.
                std::vector<double> anchorLowerBoundD2(hole.size());
                std::vector<std::size_t> jOrder(hole.size());
                for (std::size_t j = 0; j < hole.size(); ++j)
                {
                    const GlVertex &v = hole[j];
                    const double dx =
                      std::max({0.0, bboxes[s].minX - v.x(), v.x() - bboxes[s].maxX});
                    const double dy =
                      std::max({0.0, bboxes[s].minY - v.y(), v.y() - bboxes[s].maxY});
                    anchorLowerBoundD2[j] = dx * dx + dy * dy;
                    jOrder[j] = j;
                }
                std::stable_sort(jOrder.begin(), jOrder.end(), [&](std::size_t a, std::size_t b) {
                    return anchorLowerBoundD2[a] < anchorLowerBoundD2[b];
                });

                double bestD2 = -1.0;
                std::size_t bestJ = 0;
                std::size_t bestK = 0;
                double fallbackD2 = -1.0;
                std::size_t fallbackJ = 0;
                std::size_t fallbackK = 0;
                for (const std::size_t j : jOrder)
                {
                    const GlVertex &v = hole[j];
                    // Nearest UNBLOCKED solid vertex for this j, and nearest solid vertex overall.
                    double fjD2 = -1.0;
                    std::size_t fjK = 0;
                    double gjD2 = -1.0;
                    std::size_t gjK = 0;
                    const std::int32_t ccx = solidVertices.cellX(v);
                    const std::int32_t ccy = solidVertices.cellY(v);
                    const std::size_t rMax = solidVertices.maxRing(ccx, ccy);
                    for (std::size_t r = 0; r <= rMax; ++r)
                    {
                        // Every vertex in Chebyshev ring r (r >= 1) lies farther than
                        // (r - 1) * cellSize from v, so once that lower bound passes any distance
                        // a better bridge could have, no later ring can improve or even tie it:
                        // the best unblocked distance found for this vertex (fjD2), or the best
                        // this hole already has (bestD2) - a farther pair never wins, ties
                        // included (selection is strict). Without an unblocked candidate yet and
                        // without a known best, the walk must run to rMax: the fallback needs the
                        // exact nearest vertex (and is the only answer when no bridge is
                        // unblocked at all).
                        if (r > 0 && (fjD2 >= 0.0 || bestD2 >= 0.0))
                        {
                            const double lb = static_cast<double>(r - 1) * solidVertices.cellSize();
                            const double lb2 = lb * lb;
                            if ((fjD2 >= 0.0 && lb2 > fjD2) || (bestD2 >= 0.0 && lb2 > bestD2))
                            {
                                break;
                            }
                        }
                        solidVertices.gatherChebyshevRing(ccx, ccy, r, v, candidates);
                        for (const auto &[d2, k] : candidates)
                        {
                            if (gjD2 < 0.0 || d2 < gjD2 || (d2 == gjD2 && k < gjK))
                            {
                                gjD2 = d2;
                                gjK = k;
                            }
                            // Candidates arrive in the brute-force scan's (distance, index)
                            // order, so only those that could strictly improve (fjD2, fjK) -
                            // i.e. everything up to the first unblocked one - need a check.
                            const bool couldBeat =
                              (fjD2 < 0.0) || (d2 < fjD2) || (d2 == fjD2 && k < fjK);
                            if (couldBeat && !edgeGrid.isBlocked(v, valid[s][k]))
                            {
                                fjD2 = d2;
                                fjK = k;
                            }
                        }
                    }
                    // Selection by (distance, original vertex index) - the same pair the former
                    // ascending-j scan produced, whatever order jOrder visits them in.
                    if (fjD2 >= 0.0
                        && (bestD2 < 0.0 || fjD2 < bestD2 || (fjD2 == bestD2 && j < bestJ)))
                    {
                        bestD2 = fjD2;
                        bestJ = j;
                        bestK = fjK;
                    }
                    if (gjD2 >= 0.0
                        && (fallbackD2 < 0.0 || gjD2 < fallbackD2
                            || (gjD2 == fallbackD2 && j < fallbackJ)))
                    {
                        fallbackD2 = gjD2;
                        fallbackJ = j;
                        fallbackK = gjK;
                    }
                }
                const std::size_t j = (bestD2 >= 0.0) ? bestJ : fallbackJ;
                const std::size_t k = (bestD2 >= 0.0) ? bestK : fallbackK;

                // Rotate the hole to start at v, then close back onto v and the anchor w:
                // ... w, v, hole..., v, w, ... - the slit is traversed out and back.
                const GlVertex v = hole[j];
                const GlVertex w = valid[s][k];
                Polyline slit;
                slit.reserve(hole.size() + 2);
                for (std::size_t t = 0; t < hole.size(); ++t)
                {
                    slit.push_back(hole[(j + t) % hole.size()]);
                }
                slit.push_back(v);
                slit.push_back(w);

                // Splice right after the anchor's first occurrence.
                std::size_t pos = 0;
                for (std::size_t t = 0; t < loop.size(); ++t)
                {
                    if (samePoint(loop[t], w))
                    {
                        pos = t;
                        break;
                    }
                }
                loop.insert(loop.begin() + static_cast<std::ptrdiff_t>(pos) + 1, slit.begin(),
                            slit.end());
            }
        }
        result.insert(result.end(), loop.begin(), loop.end());
    }
    return result;
}

void fixWindingOrderForPhysics(Polyline &points)
{
    if (points.size() < 3)
    {
        return;
    }

    double area = 0.0;
    for (size_t i = 0; i < points.size(); ++i)
    {
        const auto &p1 = points[i];
        const auto &p2 = points[(i + 1) % points.size()]; // Замыкаем на начало

        // Формула площади: sum((x2 - x1) * (y2 + y1))
        area += (static_cast<double>(p2.x()) - p1.x()) * (static_cast<double>(p2.y()) + p1.y());
    }

    if (area > 0)
    {
        std::reverse(points.begin(), points.end());
    }
}
} // namespace

const Polyline &Tesselate::process(const Loops &src_polylines, TessMode mode)
{
    std::shared_ptr<GLUtesselator> tess;
    Polyline spareverts;
    Polyline curr_shape;

    GLenum tess_style = 0;
    tlist.clear();

    tess.reset(gluNewTess(), [](auto ptr) {
        if (ptr != nullptr)
        {
            gluDeleteTess(ptr);
        }
    });
    gluTessNormal(tess.get(), 0, 0, 1);
    gluTessProperty(tess.get(), GLU_TESS_WINDING_RULE, GLU_TESS_WINDING_NONZERO);
    gluTessProperty(tess.get(), GLU_TESS_BOUNDARY_ONLY,
                    static_cast<int>(TessMode::Contours == mode));

    // must store shared_ptr on local variables, to ensure pointer will be valid till function ends
    auto l_vertex = to_glu_callback<GLU_TESS_VERTEX>([&](GLdouble *vertex) {
        // std::cerr<<"l_vertex: "<<*vertex<<" "<<*(vertex+1)<<std::endl;
        curr_shape.emplace_back(*vertex, *(vertex + 1));
    });

    auto l_begin = to_glu_callback<GLU_TESS_BEGIN>([&](GLenum w) {
        // std::cerr<<"l_begin: "<<w<<std::endl;
        tess_style = w;
        curr_shape.clear();
    });

    auto l_error = to_glu_callback<GLU_TESS_ERROR>([](GLenum code) {
        std::cerr << "GLU Tesselation Error: " << gluErrorString(code) << std::endl;
        throw std::runtime_error("Tesselation error.");
    });

    // Boundary contours are collected separately in Contours mode so holes can be stitched into
    // their solid rings afterwards (see stitchHolesIntoSolids).
    std::vector<Polyline> contours;

    auto l_end = to_glu_callback<GLU_TESS_END>([&]() {
        if (TessMode::Contours == mode && GL_LINE_LOOP == tess_style)
        {
            contours.push_back(std::move(curr_shape));
            curr_shape.clear();
            return;
        }
        switch (tess_style)
        {
            default:
                std::cerr << "Unknown tesselation style: " << tess_style << std::endl;
                break;
            case GL_LINE_LOOP:
            case GL_TRIANGLES:
                tlist.insert(tlist.end(), curr_shape.cbegin(), curr_shape.cend());
                break;
            case GL_TRIANGLE_STRIP:
                while (curr_shape.size() > 2)
                {
                    std::for_each(curr_shape.cbegin(), curr_shape.cbegin() + 3, [&](auto &v) {
                        tlist.push_back(v);
                    });
                    curr_shape.erase(curr_shape.begin());
                }
                break;
            case GL_TRIANGLE_FAN: {
                const auto c = curr_shape.front();
                curr_shape.erase(curr_shape.begin());
                while (curr_shape.size() > 1)
                {
                    tlist.push_back(c);
                    std::for_each(curr_shape.cbegin(), curr_shape.cbegin() + 2, [&](auto &v) {
                        tlist.push_back(v);
                    });
                    curr_shape.erase(curr_shape.begin());
                }
            }
            break;
        }
        curr_shape.clear();
    });

    std::deque<std::array<GLdouble, 3>> raw_coords_pool;
    auto l_combine = to_glu_callback<GLU_TESS_COMBINE>(
      [&](GLdouble *coords, GLdouble **, GLfloat *, GLdouble **dataOut) {
          raw_coords_pool.push_back({coords[0], coords[1], coords[2]});
          *dataOut = raw_coords_pool.back().data();
          spareverts.emplace_back(*coords, *(coords + 1));
      });

    gluTessCallback(tess.get(), GLU_TESS_VERTEX, l_vertex);
    gluTessCallback(tess.get(), GLU_TESS_BEGIN, l_begin);
    gluTessCallback(tess.get(), GLU_TESS_ERROR, l_error);
    gluTessCallback(tess.get(), GLU_TESS_END, l_end);
    gluTessCallback(tess.get(), GLU_TESS_COMBINE, l_combine);

    GlPolygon arr_vert;
    std::for_each(src_polylines.cbegin(), src_polylines.cend(), [&](auto &vert) {
        GlContour cntr;
        std::for_each(vert.cbegin(), vert.cend(), [&](auto &v) {
            cntr.push_back(v.x());
            cntr.push_back(v.y());
            cntr.push_back(0);
        });
        arr_vert.push_back(cntr);
    });

    gluTessBeginPolygon(tess.get(), nullptr);
    for (auto &c : arr_vert)
    {
        gluTessBeginContour(tess.get());
        for (size_t j = 0, nj = c.size(); j < nj; j += 3)
        {
            gluTessVertex(tess.get(), c.data() + j, c.data() + j);
        }
        gluTessEndContour(tess.get());
    }
    gluTessEndPolygon(tess.get());
    tess.reset();

    if (mode == TessMode::Contours)
    {
        if (!contours.empty())
        {
            // Stitch holes into their solid rings (zero-width bridges), then normalize winding.
            tlist = stitchHolesIntoSolids(std::move(contours));
        }
        // Если нам нужен только контур для физики, приводим его к CCW
        fixWindingOrderForPhysics(tlist); // true для CCW
    }

    return tlist;
}

const Polyline &Tesselate::getTesselated() const
{
    return tlist;
}
