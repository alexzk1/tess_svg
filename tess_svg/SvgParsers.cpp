//
// Created by alex on 7/15/15.
//

#include "SvgParsers.h"

#include "node_transform.hpp"
#include "tagdparser.h"
#include "tess_svg/GlDefs.h"
#include "util_helpers.h"

#ifdef _GNU_SOURCE
    //::sincos include
    #include <math.h> //NOLINT
#endif

#include <pugixml.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

extern float BEIZER_FLATNESS;
extern std::size_t ELLIPSE_POINTS;
extern float SCENE_MIN_DIM;

namespace {
void throwIfWrongTag(const std::string &expected, const pugi::xml_node &node)
{
    if (toLower(node.name()) != expected)
    {
        throw std::runtime_error("Invalid node tag: expected " + expected + " but got "
                                 + toLower(node.name()));
    }
}

// --- Circle/ellipse LOD ---------------------------------------------------------------
// A circle whose extent is tiny compared to the scene (noise grain, texture dots) does not
// need full ELLIPSE_POINTS resolution: its chord error stays far below one pixel long before
// that. Degrade such shapes into the [kMinEllipsePoints, kLodMaxSegments] band instead of
// tessellating them at full quality. Shapes at or above kLodFullSizeRatio keep the requested
// ELLIPSE_POINTS, which stays the absolute ceiling: degradation only ever lowers it. Values
// below kMinEllipsePoints are rejected at the CLI boundary, so no silent floor is needed here.
constexpr float kLodFullSizeRatio = 0.05f; // 5% of the scene's minimum dimension
constexpr int kLodMaxSegments = 18;

/// @brief Segment count for one ellipse: full quality unless the shape is small relative
/// to the scene, in which case a kMinEllipsePoints..kLodMaxSegments-gon scaled by its extent.
int ellipseSegmentCount(float rx, float ry)
{
    const int base = static_cast<int>(std::max(static_cast<size_t>(1), ELLIPSE_POINTS));
    if (SCENE_MIN_DIM <= 0.0f)
    {
        return base; // Scene size unknown: never degrade on a guess.
    }

    // Extent uses the LARGER semi-axis: a thin sliver is still visually prominent along its
    // length and must not be degraded just because it is narrow.
    const float relativeExtent = (2.0f * std::max(rx, ry)) / SCENE_MIN_DIM;
    if (relativeExtent >= kLodFullSizeRatio)
    {
        return base;
    }

    const float t = relativeExtent / kLodFullSizeRatio; // [0, 1)
    const int degraded =
      SvgParsers::kMinEllipsePoints
      + static_cast<int>(std::lround(t * (kLodMaxSegments - SvgParsers::kMinEllipsePoints)));
    return std::min(degraded, base);
}

void generateEllipsePoints(Polyline &pts, float cx, float cy, float rx, float ry)
{
    if (rx <= 0 || ry <= 0)
    {
        return;
    }

    const int segments = ellipseSegmentCount(rx, ry);
    for (int i = 0; i < segments; ++i)
    {
        const double theta = 2.0 * std::numbers::pi * i / segments;
#ifdef _GNU_SOURCE
        double sn = 0.0, cs = 0.0;
        ::sincos(theta, &sn, &cs);
        pts.emplace_back(cx + rx * cs, cy + ry * sn);
#else
        pts.emplace_back(cx + rx * std::cos(theta), cy + ry * std::sin(theta));
#endif
    }
}

Loops pointsToLoops(std::vector<GlVertex> pts, const GlVertex::trans_matrix_t &finalTransform)
{
    for (auto &p : pts)
    {
        p.translate(finalTransform);
    }
    return {std::move(pts)};
}

const auto &nodesRegistry()
{
    // Important! Keep new node names in LOWER case.
    static const std::map<std::string, ShapeParser> reg = {
      {"path", SvgParsers::parsePath},        {"rect", SvgParsers::parseRect},
      {"circle", SvgParsers::parseCircle},    {"ellipse", SvgParsers::parseEllipse},
      {"line", SvgParsers::parseLine},        {"polygon", SvgParsers::parsePolygon},
      {"polyline", SvgParsers::parsePolygon},
    };
    return reg;
}

ShapeParser findParser(const std::string &lowerCasedNodeName)
{
    auto &reg = nodesRegistry();
    const auto it = reg.find(lowerCasedNodeName);
    if (it != reg.end())
    {
        return it->second;
    }
    return nullptr;
}

} // namespace

NodeParser::NodeParser(const pugi::xml_node &node) :
    node(node),
    nodeName_(nodeName(this->node)),
    parser(findParser(nodeName_))
{
}

bool NodeParser::isSupported() const
{
    return static_cast<bool>(parser);
}

const std::string &NodeParser::nodeName() const
{
    return nodeName_;
}

Loops NodeParser::parse(const GlVertex::trans_matrix_t &parentTransform) const
{
    if (!parser)
    {
        throw std::runtime_error("Node " + nodeName_ + " is not supported yet.");
    }
    return parser(node, parentTransform);
}

std::string NodeParser::nodeName(const pugi::xml_node &node)
{
    return toLower(node.name());
}

namespace SvgParsers {

// --- PATH ---
Loops parsePath(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    throwIfWrongTag("path", node);
    // Note, we took parameter as copy, so it is local copy change.
    updateTransform(node, parentTransform);
    return TagDParser::split(node.attribute("d").as_string(), parentTransform);
}

// --- RECT ---
Loops parseRect(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    throwIfWrongTag("rect", node);
    updateTransform(node, parentTransform);

    const auto x = node.attribute("x").as_float();
    const auto y = node.attribute("y").as_float();
    const auto w = node.attribute("width").as_float();
    const auto h = node.attribute("height").as_float();

    std::vector<GlVertex> pts = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
    return pointsToLoops(std::move(pts), parentTransform);
}

// --- CIRCLE ---
Loops parseCircle(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    throwIfWrongTag("circle", node);
    updateTransform(node, parentTransform);

    const auto cx = node.attribute("cx").as_float();
    const auto cy = node.attribute("cy").as_float();
    const auto r = node.attribute("r").as_float();

    Polyline pts;
    generateEllipsePoints(pts, cx, cy, r, r); // Для круга rx = ry
    return pointsToLoops(std::move(pts), parentTransform);
}

// --- ELLIPSE ---
Loops parseEllipse(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    throwIfWrongTag("ellipse", node);
    updateTransform(node, parentTransform);

    const auto cx = node.attribute("cx").as_float();
    const auto cy = node.attribute("cy").as_float();
    const auto rx = node.attribute("rx").as_float();
    const auto ry = node.attribute("ry").as_float();

    Polyline pts;
    generateEllipsePoints(pts, cx, cy, rx, ry);
    return pointsToLoops(std::move(pts), parentTransform);
}

// --- LINE ---
Loops parseLine(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    throwIfWrongTag("line", node);
    updateTransform(node, parentTransform);

    const auto x1 = node.attribute("x1").as_float();
    const auto y1 = node.attribute("y1").as_float();
    const auto x2 = node.attribute("x2").as_float();
    const auto y2 = node.attribute("y2").as_float();

    return pointsToLoops({{x1, y1}, {x2, y2}}, parentTransform);
}

// --- POLYGON / POLYLINE ---
Loops parsePolygon(const pugi::xml_node &node, GlVertex::trans_matrix_t parentTransform)
{
    const std::string name = toLower(node.name());
    const bool is_polygon = (name == "polygon");
    if (!is_polygon && name != "polyline")
    {
        throwIfWrongTag("polygon", node);
    }
    updateTransform(node, parentTransform);
    auto loops = TagDParser::split(node.attribute("points").as_string(), parentTransform);
    if (!loops.empty() && is_polygon)
    {
        auto &pts = loops.front();
        if (pts.size() > 2)
        {
            const GlVertex &first = pts.front();
            const GlVertex &last = pts.back();
            if (std::abs(first.x() - last.x()) > 1e-5 || std::abs(first.y() - last.y()) > 1e-5)
            {
                pts.push_back(first);
            }
        }
    }
    return loops;
}

} // namespace SvgParsers
