//
// Created by alex on 7/14/15.
//

#include "Tesselate.h"

#include "GlDefs.h"
#include "callbacks.h"
#include "tess_svg/GlDefs.h"

#include <GL/gl.h>
#include <GL/glu.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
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

/// @brief Crossing-number point-in-polygon test (ray cast towards +X, half-open on y).
bool ringContains(const Polyline &ring, const GlVertex &p)
{
    bool inside = false;
    const std::size_t n = ring.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++)
    {
        const auto &pi = ring[i];
        const auto &pj = ring[j];
        if ((pi.y() > p.y()) != (pj.y() > p.y())
            && p.x() < (pj.x() - pi.x()) * (p.y() - pi.y()) / (pj.y() - pi.y()) + pi.x())
        {
            inside = !inside;
        }
    }
    return inside;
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

/// @brief True if p lies exactly on the ring's boundary (collinear with an edge and inside its
/// bbox). Used to reject ambiguous containment when rings touch at vertices.
bool pointOnRing(const Polyline &ring, const GlVertex &p)
{
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto &a = ring[i];
        const auto &b = ring[(i + 1) % n];
        if (orientation(a, b, p) != 0)
        {
            continue;
        }
        if (p.x() >= std::min(a.x(), b.x()) - kGeoEps && p.x() <= std::max(a.x(), b.x()) + kGeoEps
            && p.y() >= std::min(a.y(), b.y()) - kGeoEps
            && p.y() <= std::max(a.y(), b.y()) + kGeoEps)
        {
            return true;
        }
    }
    return false;
}

/// @brief True if every vertex of `inner` lies strictly inside `outer` - none on its boundary.
/// Rings that merely touch (e.g. the two halves of a self-intersecting hourglass sharing the
/// crossing point) are therefore NOT nested, which keeps them separate solid loops.
bool ringIsStrictlyInside(const Polyline &inner, const Polyline &outer)
{
    for (const auto &v : inner)
    {
        if (pointOnRing(outer, v) || !ringContains(outer, v))
        {
            return false;
        }
    }
    return true;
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

/// @brief True if the candidate bridge v-w properly crosses any edge of any ring, except edges
/// incident to v or w themselves (those merely share an endpoint with the bridge).
bool bridgeIsBlocked(const GlVertex &v, const GlVertex &w, const std::vector<Polyline> &rings)
{
    for (const auto &ring : rings)
    {
        const std::size_t n = ring.size();
        for (std::size_t i = 0; i < n; ++i)
        {
            const auto &p = ring[i];
            const auto &q = ring[(i + 1) % n];
            if (samePoint(p, v) || samePoint(p, w) || samePoint(q, v) || samePoint(q, w))
            {
                continue; // edges incident to a bridge endpoint are allowed to touch it
            }
            if (segmentsProperlyCross(v, w, p, q))
            {
                return true;
            }
        }
    }
    return false;
}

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
    // crossing point - out of the hole classification.
    std::vector<int> depth(valid.size(), 0);
    for (std::size_t i = 0; i < valid.size(); ++i)
    {
        for (std::size_t j = 0; j < valid.size(); ++j)
        {
            if (i != j && ringIsStrictlyInside(valid[i], valid[j]))
            {
                ++depth[i];
            }
        }
    }

    std::vector<std::size_t> solids; // even depth, in descending area order
    std::vector<std::size_t> holes;  // odd depth
    for (std::size_t i : order)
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
            if (area < bestArea && ringIsStrictlyInside(valid[h], valid[s]))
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
    Polyline result;
    for (const std::size_t s : solids)
    {
        Polyline loop = valid[s];
        for (const std::size_t h : holesOf[s])
        {
            const Polyline &hole = valid[h];

            // Candidate anchors: v on the hole, w on this solid's original ring. Prefer the
            // shortest pair whose bridge does not cross any other geometry.
            double bestD2 = -1.0;
            std::size_t bestJ = 0;
            std::size_t bestK = 0;
            double fallbackD2 = -1.0;
            std::size_t fallbackJ = 0;
            std::size_t fallbackK = 0;
            for (std::size_t j = 0; j < hole.size(); ++j)
            {
                for (std::size_t k = 0; k < valid[s].size(); ++k)
                {
                    const double d2 = dist2(hole[j], valid[s][k]);
                    if (fallbackD2 < 0.0 || d2 < fallbackD2)
                    {
                        fallbackD2 = d2;
                        fallbackJ = j;
                        fallbackK = k;
                    }
                    if (bridgeIsBlocked(hole[j], valid[s][k], valid))
                    {
                        continue;
                    }
                    if (bestD2 < 0.0 || d2 < bestD2)
                    {
                        bestD2 = d2;
                        bestJ = j;
                        bestK = k;
                    }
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
                auto c = curr_shape.front();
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
