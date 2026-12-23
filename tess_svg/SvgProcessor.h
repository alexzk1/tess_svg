//
// Created by alex on 7/15/15.
//

#ifndef TESSVG_SVGPROCESSOR_H
#define TESSVG_SVGPROCESSOR_H

#include "processing_data.hpp"
#include "pugixml.hpp"
#include "tess_svg/GlDefs.h"

#include <functional>
#include <istream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

class xmlerror : public std::runtime_error
{
  public:
    explicit xmlerror(const std::string &_arg) :
        runtime_error(_arg)
    {
    }
};

/// @brief Single transactional transformation of the World.
using SvgWorldTransformer = std::function<void(SvgWorld &)>;

/// @brief Simple transformations (processing, like boolean intercections) chain builder.
class SvgWorldTransformers
{
  public:
    SvgWorldTransformers &addTransformer(SvgWorldTransformer trans);

    ///@brief Builds final surrounding polygon which is the result of this tool.
    [[nodiscard]]
    SvgWorld buildSurroundingPolygons(SvgWorld world);

  private:
    std::vector<SvgWorldTransformer> transformers;
};

/// @brief Load SVG file/data for further processing, it does parsing of it like accounting nested
/// translations.
/// @return SvgWolrd object which contains loaded SVG data translated into World coordinates.
SvgWorld loadSvgWorld(std::istream &src, bool clipByViewBox = true);

/**
 * @brief Merges all primitives within each group into a single set of contours (Loops).
 * This transforms <g><rect/><circle/></g> into one object with 2 Loops (or one merged loop).
 */
void unionElementsTransformer(SvgWorld &world);

/**
 * @brief Applies clip paths from <defs> to the scene elements.
 * If a clipPath is a group, it will be automatically merged into a single contour before clipping.
 */
void clipByDefsTransformer(SvgWorld &world);

/**
 * @brief Applies <mask> references (mask="url(#id)") to the scene elements and groups.
 * Mask contents were reduced to polygonal regions at parse time (see SvgWorld::masks): hard
 * black/white paints are exact, soft ones are thresholded at 50% effective luminance with a
 * warning. Each referencing element is intersected with its mask region resolved in the
 * element's (or its group's) user space; an empty region hides the element completely.
 * Must run BEFORE unionElementsTransformer, as unions lose per-element mask information.
 */
void maskElementsTransformer(SvgWorld &world);

/// @brief Extracts Loops out of @p element if any. Resolves EvenOdd winding if it had one.
/// @param element Single ParsedSvgElement object.
/// @return Loops with resolved Winding if @p element had it or std::nullopt otherwise.
std::optional<Loops> getLoopsFromElement(const ParsedSvgElement &element);

/// @brief Extracts Loops out of @p group if any. Resolves EvenOdd winding if it had one.
/// @param group is the group of ParsedSvgElement objects.
/// @return vector of Loops with resolved Winding when / if contained element had it.
std::vector<Loops> getLoopsFromGroup(const SvgGroup &group);

#endif // TESSVG_SVGPROCESSOR_H
