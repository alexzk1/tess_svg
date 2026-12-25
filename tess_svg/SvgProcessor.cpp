//
// Created by alex on 7/15/15.
//

#include "SvgProcessor.h"

#include "tess_svg/GlDefs.h"
#include "tess_svg/SvgParsers.h"
#include "tess_svg/clip_registry.hpp"
#include "tess_svg/geometry_engine.hpp"
#include "tess_svg/node_transform.hpp"
#include "tess_svg/processing_data.hpp"
#include "tess_svg/svg_color.hpp"
#include "tess_svg/util_helpers.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <format>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

extern float SCENE_MIN_DIM;

namespace {

constexpr auto kDefsRecursionZero = std::numeric_limits<std::size_t>::max() / 2;

template <HasAttributesMap taObject>
std::optional<std::string> getUrlRefId(const taObject &obj, const std::string &attrName)
{
    const auto it = obj.attributes.find(attrName);
    if (it != obj.attributes.end() && it->second.find("url(#") != std::string::npos)
    {
        return ClipRegistry::extractIdFromUrl(it->second);
    }
    return std::nullopt;
}

template <HasAttributesMap taObject>
std::optional<std::string> getClipPathId(const taObject &obj)
{
    return getUrlRefId(obj, "clip-path");
}

template <HasAttributesMap taObject>
std::optional<std::string> getMaskPathId(const taObject &obj)
{
    return getUrlRefId(obj, "mask");
}

/// @brief Finds a `name:` declaration inside a raw `style="..."` attribute value.
/// @return Trimmed value of the LAST matching declaration (CSS cascade within the attribute),
/// or std::nullopt when the value is empty or the declaration is absent.
std::optional<std::string> inlineStyleDeclaration(const std::string &styleAttr,
                                                  const std::string &name)
{
    static const auto trim = [](std::string s) {
        static const auto notSpace = [](unsigned char c) {
            return !std::isspace(c);
        };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    };

    std::optional<std::string> found;
    std::size_t pos = 0;
    while (pos < styleAttr.size())
    {
        const auto semi = styleAttr.find(';', pos);
        const std::string declaration =
          styleAttr.substr(pos, (semi == std::string::npos) ? std::string::npos : semi - pos);
        const auto colon = declaration.find(':');
        if (colon != std::string::npos && toLower(trim(declaration.substr(0, colon))) == name)
        {
            found = trim(declaration.substr(colon + 1));
        }
        if (semi == std::string::npos)
        {
            break;
        }
        pos = semi + 1;
    }
    return found;
}

/// @brief Finds a `name:` declaration inside an element's `style` attribute map entry.
/// @return Trimmed value of the LAST matching declaration (CSS cascade within the attribute),
/// or std::nullopt when the attribute or the declaration is absent.
std::optional<std::string> inlineStyleValue(const std::map<std::string, std::string> &attributes,
                                            const std::string &name)
{
    const auto it = attributes.find("style");
    if (it == attributes.end())
    {
        return std::nullopt;
    }
    return inlineStyleDeclaration(it->second, name);
}

/// @brief True when the element's own `fill` paints nothing (`fill="none"`), found in the inline
/// style (which overrides the presentation attribute per CSS cascade) or in the attribute itself.
/// Own attributes only: CSS inheritance from ancestors is not modelled, consistent with the mask
/// paint resolution in collectMaskPaints.
bool hasNoneFill(const pugi::xml_node &node)
{
    if (const char *style = node.attribute("style").value(); style != nullptr)
    {
        if (const auto styleFill = inlineStyleDeclaration(style, "fill"))
        {
            return svg_color::isNonePaint(*styleFill);
        }
    }
    const char *fill = node.attribute("fill").value();
    return fill != nullptr && svg_color::isNonePaint(fill);
}

/// @brief Accumulates the hard keep/cut paint operations of one <mask>, in document order.
struct MaskPaintCollector
{
    std::vector<geometry_engine::MaskPaint> paints;
    bool strokeIgnoredWarned = false;
};

/// @brief Resolves the effective (luminance x opacity) of a mask shape's fill into a paint op.
/// Soft paints (non pure-black/white or partial opacity) are thresholded at 50% effective
/// luminance and reported on stderr, as they cannot be represented exactly by polygons.
void collectMaskPaints(const ParsedSvgElement &element, MaskPaintCollector &collector)
{
    // Strokes are ignored: shape parsers produce fill geometry only, so a stroked mask paint
    // cannot be reduced to its true footprint. Warn once per mask.
    const auto strokeIt = element.attributes.find("stroke");
    if (strokeIt != element.attributes.end() && !svg_color::isNonePaint(strokeIt->second)
        && !collector.strokeIgnoredWarned)
    {
        collector.strokeIgnoredWarned = true;
        std::cerr << "Warning: stroke inside a <mask> is ignored (fill geometry only), element '"
                  << element.id() << "'.\n";
    }

    // `style` declarations override presentation attributes (CSS cascade).
    std::optional<std::string> fillValue = inlineStyleValue(element.attributes, "fill");
    if (!fillValue)
    {
        if (const auto it = element.attributes.find("fill"); it != element.attributes.end())
        {
            fillValue = it->second;
        }
    }

    double alpha = 1.0;
    if (const auto styleOpacity = inlineStyleValue(element.attributes, "opacity"); styleOpacity)
    {
        alpha *= svg_color::parseOpacity(*styleOpacity);
    }
    else if (const auto it = element.attributes.find("opacity"); it != element.attributes.end())
    {
        alpha *= svg_color::parseOpacity(it->second);
    }
    if (const auto styleFillOpacity = inlineStyleValue(element.attributes, "fill-opacity");
        styleFillOpacity)
    {
        alpha *= svg_color::parseOpacity(*styleFillOpacity);
    }
    else if (const auto it = element.attributes.find("fill-opacity");
             it != element.attributes.end())
    {
        alpha *= svg_color::parseOpacity(it->second);
    }

    // Missing `fill` defaults to black per SVG spec -> a hard cut. fill="none" paints nothing.
    double luminance = 0.0;
    if (fillValue)
    {
        if (svg_color::isNonePaint(*fillValue))
        {
            return;
        }
        const auto parsed = svg_color::parseSolidLuminance(*fillValue);
        if (!parsed)
        {
            std::cerr << "Warning: unresolvable fill '" << *fillValue << "' on mask element '"
                      << element.id()
                      << "' (gradient/pattern/unknown color); the paint is skipped.\n";
            return;
        }
        luminance = *parsed;
    }

    const double effective = luminance * alpha;
    const bool hard = (alpha >= 1.0) && (luminance <= 0.0 || luminance >= 1.0);
    if (auto geometry = getLoopsFromElement(element); geometry)
    {
        const bool adds = hard ? (luminance >= 1.0) : [&effective, &element]() {
            const bool adds = (effective >= 0.5);
            std::cerr << "Warning: soft mask paint on element '" << element.id() << "' (effective "
                      << "luminance " << effective << ") thresholded at 50% -> "
                      << (adds ? "keep" : "cut") << ".\n";
            return adds;
        }();
        collector.paints.push_back(geometry_engine::MaskPaint{std::move(*geometry), adds});
    }
}

/// @brief id -> reduced mask region lookup. Mirrors ClipRegistry::findClipperById so that
/// clipGroupElements resolves masks with the same flow as clip paths.
struct MaskLookup
{
    const std::unordered_map<std::string, std::vector<Loops>> &masks;

    [[nodiscard]]
    std::optional<std::vector<Loops>> findClipperById(const std::string &id) const
    {
        const auto it = masks.find(id);
        if (it != masks.end())
        {
            return it->second;
        }
        return std::nullopt;
    }
};

struct RecursionParameters
{
    GlVertex::trans_matrix_t parentTrans = GlVertex::getIdentity();
    Loops singleNodeLoops{};
    /// @brief Effective transform of a parsed leaf element (ancestors + own `transform`), set in
    /// the leaf branch of parseSvgWorld and copied into the created ParsedSvgElement.
    GlVertex::trans_matrix_t worldTransform = GlVertex::getIdentity();
    /// @brief True for renderable scene content. False inside <defs>/<clipPath>/<mask>, where
    /// `fill` is irrelevant: clip paths use raw shape geometry regardless of paint, and mask
    /// paints resolve their own fill policy (collectMaskPaints).
    bool sceneSpace = false;
};

// Вспомогательная функция для отсечения одного ребра против одной стороны границы (AABB Clipping)
void clipAgainstSide(Polyline &loop, auto isInside, auto getIntersectFunc)
{
    if (loop.empty())
    {
        return;
    }

    std::vector<GlVertex> output;
    output.reserve(loop.size());

    for (std::size_t i = 0; i < loop.size(); ++i)
    {
        const auto &current = loop[i];
        // Для замкнутых контуров используем следующий элемент, последний соединяем с первым
        const auto &next = loop[(i + 1) % loop.size()];

        const bool currInside = isInside(current);
        const bool nextInside = isInside(next);

        if (currInside && nextInside)
        {
            // Оба внутри — просто берем следующую точку
            output.push_back(next);
        }
        else if (currInside && !nextInside)
        {
            // Выход из области: добавляем точку пересечения
            output.push_back(getIntersectFunc(current, next));
        }
        else if (!currInside && nextInside)
        {
            // Вход в область: добавляем точку пересечения И саму следующую точку
            output.push_back(getIntersectFunc(current, next));
            output.push_back(next);
        }
    }
    loop = std::move(output);
}

void clipLoopToViewBox(std::vector<GlVertex> &loop, const SvgViewBox &box)
{
    if (loop.empty())
    {
        return;
    }

    // 1. Отсекаем по Левой границе (X < left)
    clipAgainstSide(
      loop,
      [&](const GlVertex &p) {
          return p.x() >= box.left;
      },
      [&](const GlVertex &a, const GlVertex &b) {
          const auto t = static_cast<float>((box.left - a.x()) / (b.x() - a.x()));
          return GlVertex{box.left, a.y() + t * (b.y() - a.y())};
      });

    // 2. Отсекаем по Правой границе (X > right)
    clipAgainstSide(
      loop,
      [&](const GlVertex &p) {
          return p.x() <= (box.left + box.width);
      },
      [&](const GlVertex &a, const GlVertex &b) {
          const auto t = ((box.left + box.width) - a.x()) / (b.x() - a.x());
          return GlVertex{box.left + box.width, a.y() + t * (b.y() - a.y())};
      });

    // 3. Отсекаем по Верхней границе (Y < top)
    clipAgainstSide(
      loop,
      [&](const GlVertex &p) {
          return p.y() >= box.top;
      },
      [&](const GlVertex &a, const GlVertex &b) {
          const auto t = (box.top - a.y()) / (b.y() - a.y());
          return GlVertex{a.x() + t * (b.x() - a.x()), box.top};
      });

    // 4. Отсекаем по Нижней границе (Y > bottom)
    clipAgainstSide(
      loop,
      [&](const GlVertex &p) {
          return p.y() <= (box.top + box.height);
      },
      [&](const GlVertex &a, const GlVertex &b) {
          const auto t = ((box.top + box.height) - a.y()) / (b.y() - a.y());
          return GlVertex{a.x() + t * (b.x() - a.x()), box.top + box.height};
      });
}

void parseSvgWorld(SvgWorld &output, std::size_t recursionLevel, const pugi::xml_node &node,
                   RecursionParameters &params)
{
    const NodeParser parser(node);

    if (parser.isSupported())
    {
        // Bottom of the recursion - single node which cannot have children.
        if (0u == recursionLevel || kDefsRecursionZero == recursionLevel) [[unlikely]]
        {
            throw std::runtime_error(
              "SVG is broken. Root object must be <svg> or <defs> or <clipPath>.");
        }
        // fill="none" paints nothing: the shape has no filled area, so in renderable scene space
        // it must not contribute geometry - solidifying it would add mass and shift the CoM
        // downstream. Strokes are out of scope for this fill-geometry compiler, so stroke-only
        // shapes are dropped entirely rather than approximated as thin rings.
        if (params.sceneSpace && hasNoneFill(node))
        {
            return;
        }
        params.singleNodeLoops = parser.parse(params.parentTrans);
        // Effective transform of this leaf: ancestors' transforms composed with the leaf's
        // own `transform` attribute. The shape parsers fold the own transform into geometry
        // internally, so replicate it here to resolve clip masks later on.
        params.worldTransform = params.parentTrans;
        updateTransform(node, params.worldTransform);
        if (output.viewBox.has_value())
        {
            for (auto &loop : params.singleNodeLoops)
            {
                clipLoopToViewBox(loop, *output.viewBox);
            }
        }
    }
    else
    {
        const bool groupped = (parser.nodeName() == "g");
        const std::string parentId(node.attribute("id").as_string());

        // Combined parents' transformation; the scene-space flag travels with the copy so nested
        // groups keep dropping fill="none" leaves (defs/clipPath/mask branches reset it).
        RecursionParameters childrenParams = params;
        updateTransform(node, childrenParams.parentTrans);

        if (groupped)
        {
            // Result will have group with multiply results.
            SvgGroup g{parentId, {}, {}};
            g.setAttributes(node);
            // User space of this group: ancestors' transforms composed with its own `transform`.
            // Clip masks referenced by the group itself resolve in this space (SVG 1.1:
            // clipPathUnits="userSpaceOnUse").
            g.worldTransform = childrenParams.parentTrans;
            output.scene.emplace_back(std::move(g));
        }

        for (pugi::xml_node childNode = node.first_child(); childNode;
             childNode = childNode.next_sibling())
        {
            // Note, it will try to parse <defs><defs></defs></defs> too, however nested one is
            // invalid and will be lost any way.
            if (NodeParser::nodeName(childNode) == "defs") [[unlikely]]
            {
                // Any number of <defs> siblings per node is valid SVG; each one contributes its
                // contents to world.defs and none of them renders.
                SvgWorld tmp;
                RecursionParameters defsRecursion{};
                // Passing <defs> node itself as it would be <svg>.
                parseSvgWorld(tmp, kDefsRecursionZero, childNode, defsRecursion);
                // Treating <defs> as new <svg> in terms of geometry elements.
                appendVectors(output.defs, std::move(tmp.scene));
                // <mask> children of <defs> landed in the temporary world's mask map - move them
                // to the outer world, otherwise they would be silently dropped.
                for (auto &maskEntry : tmp.masks)
                {
                    output.masks.insert_or_assign(maskEntry.first, std::move(maskEntry.second));
                }
                continue;
            }
            if (NodeParser::nodeName(childNode) == "clippath") [[unlikely]]
            {
                // Any number of <clipPath> siblings per node is valid SVG; each one keeps its
                // own id so that every url(#...) reference resolves.
                SvgWorld tmp;
                RecursionParameters defsRecursion{};
                parseSvgWorld(tmp, kDefsRecursionZero, childNode, defsRecursion);
                // Any <mask> nested inside the clipPath resolves into the outer world too.
                for (auto &maskEntry : tmp.masks)
                {
                    output.masks.insert_or_assign(maskEntry.first, std::move(maskEntry.second));
                }
                // Fix Id of clipPath
                const std::string clipPathId = childNode.attribute("id").as_string();
                if (!clipPathId.empty() && !tmp.scene.empty())
                {
                    // A clipPath with several shapes must clip by their UNION: merge all parsed
                    // shape groups into ONE group carrying the clipPath id. Previously only the
                    // first shape's group got the id, so the remaining shapes were cached under
                    // their own names and silently never resolved.
                    SvgGroup merged;
                    merged.id_ = clipPathId;
                    for (auto &group : tmp.scene)
                    {
                        appendVectors(merged.elements, std::move(group.elements));
                    }
                    tmp.scene.clear();
                    tmp.scene.emplace_back(std::move(merged));
                }

                if (recursionLevel >= kDefsRecursionZero) [[unlikely]]
                {
                    // Case of <defs><clipPath></clipPath></defs>
                    appendVectors(output.scene, tmp.scene);
                }
                appendVectors(output.defs, std::move(tmp.scene));
                continue;
            }
            if (NodeParser::nodeName(childNode) == "mask") [[unlikely]]
            {
                // <mask> never renders: its contents are reduced to a polygonal region (hard
                // black/white paints are exact; soft ones are thresholded at 50% with a warning)
                // and resolved against the elements/groups referencing it by mask="url(#id)" -
                // the same flow as clip paths. This also covers <mask> OUTSIDE <defs> (valid
                // SVG), whose contents used to leak into the scene as phantom geometry.
                SvgWorld tmp;
                RecursionParameters defsRecursion{};
                parseSvgWorld(tmp, kDefsRecursionZero, childNode, defsRecursion);

                const std::string maskId = childNode.attribute("id").as_string();
                if (maskId.empty())
                {
                    std::cerr << "Warning: <mask> without id cannot be referenced; its contents "
                                 "are ignored.\n";
                    continue;
                }

                MaskPaintCollector collector;
                for (const auto &group : tmp.scene)
                {
                    for (const auto &element : group.elements)
                    {
                        collectMaskPaints(element, collector);
                    }
                }
                output.masks[maskId] = geometry_engine::buildMaskRegion(collector.paints);
                continue;
            }
            childrenParams.singleNodeLoops.clear();
            parseSvgWorld(output, recursionLevel + 1, childNode, childrenParams);

            if (childrenParams.singleNodeLoops.size() > 0)
            {
                ParsedSvgElement tess;
                tess.setAttributes(childNode);
                tess.worldTransform = childrenParams.worldTransform;
                if (!groupped)
                {
                    // <svg><rect/></svg> case.
                    // Result will have 1 "group" which will have 1 element.
                    output.scene.emplace_back(SvgGroup{tess.id(), {}, {}});
                }

                const auto providedLoopsSize = childrenParams.singleNodeLoops.size();

                tess.data = std::move(childrenParams.singleNodeLoops);
                output.scene.back().elements.emplace_back(std::move(tess));

                // This is to ensure debuger lies and code is ok, debugger reports variant as not
                // set.
                const auto *loops = std::get_if<Loops>(&output.scene.back().elements.back().data);
                if (!loops || loops->size() != providedLoopsSize) [[unlikely]]
                {
                    throw std::runtime_error("Missed data!");
                }
            }
        }
    }
}

// Collapses SvgGroups into collection of the Loops (used witn Union).
std::vector<Loops> collapseGroups(const std::vector<SvgGroup> &groups)
{
    if (groups.empty())
    {
        return {};
    }
    std::vector<Loops> res;
    res.reserve(groups.size());

    for (const auto &group : groups)
    {
        appendVectors(res, getLoopsFromGroup(group));
    }
    return res;
}

void setNewElementId(ParsedSvgElement &element, std::size_t index)
{
    element.attributes["id"] = std::format("entity_{}", index);
}

/**
 * @brief Reconstructs a hierarchical structure from flattened topological islands.
 * Each island (set of loops) is treated as a distinct physical entity.
 *
 * @param islands A vector of 'Loops', where each entry is an independent island (outer + holes).
 * @return std::vector<SvgGroup> A collection of groups, each containing one element.
 */
std::vector<SvgGroup> restoreGroups(std::vector<Loops> islands)
{
    if (islands.empty())
    {
        return {};
    }

    std::vector<SvgGroup> groups;
    groups.reserve(islands.size());

    for (std::size_t i = 0; i < islands.size(); ++i)
    {
        // 1. Create the element representing this specific island
        ParsedSvgElement element;
        element.data = std::move(islands[i]); // Type: Loops

        // Generate unique ID for the element
        setNewElementId(element, i);

        // 2. Create a group to wrap this element (maintaining hierarchy integrity)
        SvgGroup group;
        group.id_ = std::format("grp_{}", i);
        group.elements.emplace_back(std::move(element));

        groups.emplace_back(std::move(group));
    }

    return groups;
}

template <typename taRegistry, typename taClipIdProvider, typename taMaskSpaceProvider>
SvgGroup clipGroupElements(const taRegistry &clips, const SvgGroup &original_group,
                           const taClipIdProvider &clipIdProvider,
                           const taMaskSpaceProvider &maskSpaceProvider,
                           bool dropOnEmptyRegion = false)
{
    SvgGroup processed_group = original_group.cloneNoElements();

    for (auto &element : original_group.elements)
    {
        if (element.isFinal()) [[unlikely]]
        {
            throw std::runtime_error("Cannot clip finalized elements.");
        }
        if (element.isEmpty()) [[unlikely]]
        {
            throw std::runtime_error("Cannot clip empty element.");
        }
        if (const auto id = clipIdProvider(element))
        {
            const auto mask = clips.findClipperById(*id);
            if (!mask) [[unlikely]]
            {
                throw std::runtime_error("Missing clipping mask was requested: " + *id);
            }
            // A defined-but-empty region hides the element completely (e.g. an all-black <mask>).
            // intersectWithMasks treats an empty clip list as identity, so this must short-circuit
            // here instead of flowing into the intersection below.
            if (mask->empty() && dropOnEmptyRegion) [[unlikely]]
            {
                continue;
            }
            const auto subject = getLoopsFromElement(element);
            if (!subject) [[unlikely]]
            {
                throw std::runtime_error(
                  "Not possible happened: there are no loops when we need it.");
            }
            // Masks are cached in raw <defs> space; bring them into the user space of the
            // element (or of its group) that references the clipPath before intersecting.
            auto mask_islands = *mask;
            const auto mask_space = maskSpaceProvider(element);
            for (auto &island : mask_islands)
            {
                for (auto &ring : island)
                {
                    for (auto &vertex : ring)
                    {
                        vertex.translate(mask_space);
                    }
                }
            }
            // Выполняем пересечение. Результат - std::vector<Loops>
            auto result_islands = geometry_engine::intersectWithMasks(*subject, mask_islands);
            if (result_islands.empty())
            {
                // Объект полностью отсечен — ничего не добавляем в группу
                continue;
            }
            else if (result_islands.size() == 1)
            {
                // Объект остался одним островом - заменяем его данные
                ParsedSvgElement new_elem = element;
                new_elem.data = std::move(result_islands[0]);
                processed_group.elements.emplace_back(std::move(new_elem));
            }
            else
            {
                // ОБЪЕКТ РАСЩЕПИЛСЯ!
                // Каждый остров становится новым элементом в этой же группе
                std::size_t index = 0;
                for (auto &island : result_islands)
                {
                    ParsedSvgElement split_elem = element;
                    setNewElementId(split_elem, index++);
                    split_elem.data = std::move(island);
                    processed_group.elements.emplace_back(std::move(split_elem));
                }
            }
        }
        else
        {
            // --- СЦЕНАРИЙ NO CLIP ---
            // Если маски нет, оставляем элемент нетронутым и сохраняем в группе.
            processed_group.elements.push_back(element);
        }
    }
    return processed_group;
}

} // namespace

namespace {

/// @brief Parses an SVG length attribute ("100", "100px", "100mm") into a positive number of
/// user units. Percentage values are viewport-relative and cannot be resolved from the root
/// tag alone, so they are rejected. Trailing unit suffixes are ignored.
std::optional<float> parseLengthAttribute(const char *raw)
{
    if (raw == nullptr || *raw == '\0')
    {
        return std::nullopt;
    }
    std::istringstream ss(raw);
    float value = 0.0f;
    ss >> value;
    if (ss.fail() || !(value > 0.0f))
    {
        return std::nullopt;
    }
    if (ss.peek() == '%')
    {
        return std::nullopt;
    }
    return value;
}

/// @brief Minimum scene dimension (user units) used as the reference for circle/ellipse LOD.
/// The viewBox wins (it defines the authoritative user space); width/height attributes are
/// the fallback. Returns 0 when the root declares no usable size - LOD then stays off.
float sceneMinDimFromRoot(const pugi::xml_node &root)
{
    if (const char *viewBoxRaw = root.attribute("viewBox").value();
        viewBoxRaw != nullptr && *viewBoxRaw != '\0')
    {
        std::istringstream ss(viewBoxRaw);
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        if (ss >> x >> y >> w >> h && w > 0.0f && h > 0.0f)
        {
            return std::min(w, h);
        }
    }

    const std::optional<float> w = parseLengthAttribute(root.attribute("width").value());
    const std::optional<float> h = parseLengthAttribute(root.attribute("height").value());
    if (w.has_value() && h.has_value())
    {
        return std::min(*w, *h);
    }
    if (w.has_value())
    {
        return *w;
    }
    if (h.has_value())
    {
        return *h;
    }
    return 0.0f;
}

} // namespace

SvgWorld loadSvgWorld(std::istream &src, bool clipByViewBox)
{
    SvgWorld world;
    pugi::xml_document doc;

    const auto svgTree = doc.load(src);
    if (svgTree.status != pugi::status_ok)
    {
        std::cerr << "Error parsing file, status: " << svgTree.status << ": "
                  << svgTree.description() << std::endl;
        throw xmlerror(svgTree.description());
    }

    if (std::string(doc.first_child().name()) != "svg")
    {
        throw xmlerror("Svg file must have root tag <svg>.");
    }

    // LOD reference for circle/ellipse degradation. Reset per document so a previously
    // loaded scene never leaks into this one; 0 disables degradation.
    SCENE_MIN_DIM = sceneMinDimFromRoot(doc.first_child());

    // Set the field before recursion, as it may use viewBox.
    if (clipByViewBox)
    {
        if (const char *viewBox_raw = doc.first_child().attribute("viewBox").value();
            viewBox_raw && *viewBox_raw != '\0')
        {
            std::istringstream ss(viewBox_raw);
            if (float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; ss >> x >> y >> w >> h)
            {
                world.viewBox = SvgViewBox{
                  .left = x,
                  .top = y,
                  .width = w,
                  .height = h,
                };
            }
            else
            {
                // We had viewbox and it was wrong - terminate, let caller to figure.
                throw xmlerror("Failed to parse viewBox: " + std::string(viewBox_raw));
            }
        }
    }
    RecursionParameters initialParams{};
    // The root <svg> and everything below it is renderable scene content; the defs/clipPath/mask
    // branches recurse with a fresh RecursionParameters, which resets the flag for their contents.
    initialParams.sceneSpace = true;
    parseSvgWorld(world, 0u, doc.first_child(), initialParams);

    return world;
}

SvgWorldTransformers &SvgWorldTransformers::addTransformer(SvgWorldTransformer trans)
{
    transformers.emplace_back(std::move(trans));
    return *this;
}

SvgWorld SvgWorldTransformers::buildSurroundingPolygons(SvgWorld world)
{
    for (const auto &trans : transformers)
    {
        if (trans)
        {
            trans(world);
        }
    }

    finalizeGroupsContours(world.scene);
    world.defs.clear(); // Note, it is a copy!
    world.masks.clear();
    return world;
}

void unionElementsTransformer(SvgWorld &world)
{
    auto loops = collapseGroups(world.scene);
    loops = geometry_engine::unionShapes(loops);
    world.scene = restoreGroups(std::move(loops));
}

void clipByDefsTransformer(SvgWorld &world)
{
    const ClipRegistry clips(world.defs);
    if (clips.empty()) [[likely]]
    {
        // Nothing to do, no clips were defined in SVG.
        return;
    }

    std::vector<SvgGroup> new_scene;

    for (const auto &original_group : world.scene)
    {
        // Apply clipping defined for each element. Element clips resolve in the element's own
        // user space (ancestors' transforms composed with its `transform`).
        SvgGroup processed_group = clipGroupElements(
          clips, original_group,
          [](auto &element) {
              return getClipPathId(element);
          },
          [](const auto &element) {
              return element.worldTransform;
          });
        if (!processed_group.elements.empty())
        {
            // Now apply group wide clipping. Group clips resolve in the group's own user space,
            // not in each child's space (children may carry additional own transforms).
            processed_group = clipGroupElements(
              clips, processed_group,
              [id = getClipPathId(processed_group)](auto &) {
                  return id;
              },
              [trans = processed_group.worldTransform](const auto &) {
                  return trans;
              });
        }
        if (!processed_group.elements.empty())
        {
            new_scene.push_back(std::move(processed_group));
        }
    }
    world.scene = std::move(new_scene);
}

void maskElementsTransformer(SvgWorld &world)
{
    if (world.masks.empty()) [[likely]]
    {
        // Nothing to do, no <mask> was defined in SVG.
        return;
    }

    const MaskLookup masks{world.masks};
    std::vector<SvgGroup> new_scene;

    for (const auto &original_group : world.scene)
    {
        // Apply the mask referenced by each element. Mask regions resolve in the element's own
        // user space (ancestors' transforms composed with its `transform`), like clip paths.
        // Intersection distributes over union, so masking element-by-element then unioning later
        // equals masking the whole rendered group at once.
        SvgGroup processed_group = clipGroupElements(
          masks, original_group,
          [](auto &element) {
              return getMaskPathId(element);
          },
          [](const auto &element) {
              return element.worldTransform;
          },
          /*dropOnEmptyRegion=*/true);
        if (!processed_group.elements.empty())
        {
            // Now apply the group-wide mask: it resolves in the group's own user space, not in
            // each child's space (children may carry additional own transforms).
            processed_group = clipGroupElements(
              masks, processed_group,
              [id = getMaskPathId(processed_group)](auto &) {
                  return id;
              },
              [trans = processed_group.worldTransform](const auto &) {
                  return trans;
              },
              /*dropOnEmptyRegion=*/true);
        }
        if (!processed_group.elements.empty())
        {
            new_scene.push_back(std::move(processed_group));
        }
    }
    world.scene = std::move(new_scene);
}

std::optional<Loops> getLoopsFromElement(const ParsedSvgElement &element)
{
    if (auto *p = std::get_if<Loops>(&element.data))
    {
        // 1. Пытаемся найти clip-rule, если его нет — ищем fill-rule
        std::string ruleValue = "nonzero"; // Дефолт по спецификации SVG

        auto it = element.attributes.find("clip-rule");
        if (it != element.attributes.end())
        {
            ruleValue = toLower(it->second);
        }
        else
        {
            it = element.attributes.find("fill-rule");
            if (it != element.attributes.end())
            {
                ruleValue = toLower(it->second);
            }
        }

        // 2. Обработка неподдерживаемого inherit
        if (ruleValue == "inherit")
        {
            throw std::runtime_error(
              "getLoopsFromElement error: 'inherit' for clip-rule/fill-rule is not supported.");
        }

        // 3. Определяем финальный режим для вашего геометрического движка
        const bool isEvenOdd = (ruleValue == "evenodd");
        if (isEvenOdd)
        {
            // 2. Если это EvenOdd, мы ОБЯЗАТЕЛЬНО разрешаем его внутреннюю топологию прямо
            // сейчас. Эта функция превратит набор контуров с разным направлением в
            // корректно ориентированные "острова и дырки".
            return geometry_engine::resolveEvenOddInternalTopology(*p);
        }
        else
        {
            // 3. Если правило другое (например, NonZero по умолчанию),
            // просто добавляем контуры как есть.
            return *p;
        }
    }
    return std::nullopt;
}

std::vector<Loops> getLoopsFromGroup(const SvgGroup &group)
{
    std::vector<Loops> all_elements_loops;
    for (const auto &element : group.elements)
    {
        if (auto opt = getLoopsFromElement(element))
        {
            all_elements_loops.emplace_back(std::move(*opt));
        }
        // Do not throw, as it could be gradient, for example. Just pass.
    }
    return all_elements_loops;
}
