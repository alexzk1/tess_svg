#include "tess_svg/GlDefs.h"
#include "tess_svg/SvgProcessor.h"
#include "tess_svg/processing_data.hpp"
#include "tess_svg/svg_color.hpp"
#include "tests_utils.hpp"

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <numbers>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>

#include <gtest/gtest.h>

namespace Test {

// --- svg_color: solid paint resolution ----------------------------------------------------------

class SvgColorTest : public ::testing::Test
{
  public:
    static double luminanceOrFail(const std::string &value)
    {
        auto lumi = svg_color::parseSolidLuminance(value);
        if (!lumi.has_value()) [[unlikely]]
        {
            ADD_FAILURE() << "parseSolidLuminance() returned nullopt.";
            return std::numeric_limits<double>::max();
        }
        return *lumi;
    }
};

TEST_F(SvgColorTest, SolidLuminanceFormats)
{
    EXPECT_EQ(svg_color::parseSolidLuminance("white"), 1.0);
    EXPECT_EQ(svg_color::parseSolidLuminance("BLACK"), 0.0); // values keep their original case
    EXPECT_DOUBLE_EQ(luminanceOrFail("#fff"), 1.0);
    EXPECT_DOUBLE_EQ(luminanceOrFail("#000000"), 0.0);
    EXPECT_NEAR(luminanceOrFail("#808080"), 128.0 / 255.0, 1e-9);
    EXPECT_DOUBLE_EQ(luminanceOrFail("rgb(255, 255, 255)"), 1.0);
    EXPECT_DOUBLE_EQ(luminanceOrFail("rgb(50%, 50%, 50%)"), 0.5);

    // SVG 1.1 mask luminance weights: 0.2126 R + 0.7152 G + 0.0722 B.
    EXPECT_NEAR(luminanceOrFail("#ff0000"), 0.2126, 1e-9);
    EXPECT_NEAR(luminanceOrFail("#00ff00"), 0.7152, 1e-9);
    EXPECT_NEAR(luminanceOrFail("#0000ff"), 0.0722, 1e-9);
}

TEST_F(SvgColorTest, UnresolvablePaintsReturnNullopt)
{
    // Named colors beyond white/black, gradients, patterns, currentColor, malformed values.
    EXPECT_FALSE(svg_color::parseSolidLuminance("red").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("url(#grad)").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("currentColor").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("#12").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("#gggggg").has_value());
    EXPECT_FALSE(svg_color::parseSolidLuminance("rgb(1, 2)").has_value());

    EXPECT_TRUE(svg_color::isNonePaint("none"));
    EXPECT_TRUE(svg_color::isNonePaint("NONE"));
    EXPECT_FALSE(svg_color::isNonePaint("white"));
}

TEST_F(SvgColorTest, OpacityParsingClampsAndFallsBack)
{
    EXPECT_DOUBLE_EQ(svg_color::parseOpacity("0.5"), 0.5);
    EXPECT_DOUBLE_EQ(svg_color::parseOpacity("2"), 1.0);  // clamped to [0, 1]
    EXPECT_DOUBLE_EQ(svg_color::parseOpacity("-1"), 0.0); // clamped to [0, 1]
    EXPECT_DOUBLE_EQ(svg_color::parseOpacity(""), 1.0);   // SVG default
    EXPECT_DOUBLE_EQ(svg_color::parseOpacity("nonsense"), 1.0);
}

// --- Pipeline: <mask> resolution
// ------------------------------------------------------------------

namespace {

SvgWorld runMaskPipeline(const std::string &svg)
{
    std::stringstream ss(svg);
    // Mirror main.cpp: clip, then mask, then union - masks must resolve before unions lose
    // per-element information.
    return SvgWorldTransformers()
      .addTransformer(&clipByDefsTransformer)
      .addTransformer(&maskElementsTransformer)
      .addTransformer(&unionElementsTransformer)
      .buildSurroundingPolygons(loadSvgWorld(ss));
}

} // namespace

class MaskIntegrationTest : public ::testing::Test, public TestUtils
{
  protected:
    /// @brief Number of finalized entities (Polyline elements) in the world.
    static std::size_t countFinalEntities(const SvgWorld &world)
    {
        std::size_t count = 0;
        for (const auto &group : world.scene)
        {
            for (const auto &element : group.elements)
            {
                count += element.isFinal() ? 1u : 0u;
            }
        }
        return count;
    }

    /// @brief Total area magnitude across all entities. The sign of a finalized (stitched) loop
    /// depends on the input winding, so these tests assert magnitudes.
    static double totalEntityArea(const SvgWorld &world)
    {
        double total = 0.0;
        for (const auto &group : world.scene)
        {
            for (const auto &element : group.elements)
            {
                total += std::abs(calculateElementArea(element));
            }
        }
        return total;
    }
};

// Regression: <mask> used to be ignored entirely - a masked shape came out SOLID, silently
// corrupting every mass/CoM integral computed downstream. Hard black/white paints must now punch
// exact holes (stitched into the outer contour with zero-width bridges by the tessellator).
TEST_F(MaskIntegrationTest, HardMaskPunchesExactHoleThroughPipeline)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="donut">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="black"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#donut)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);

    ASSERT_EQ(world.scene.size(), 1u);
    ASSERT_EQ(world.scene[0].elements.size(), 1u);
    ASSERT_EQ(countFinalEntities(world), 1u);

    // One island with the hole stitched in: area = 100^2 - pi*20^2 within circle rasterization.
    const double exactArea = 100.0 * 100.0 - std::numbers::pi_v<double> * 20.0 * 20.0;
    EXPECT_NEAR(totalEntityArea(world), exactArea, 1.0);

    // Symmetric hole keeps the centroid at the square's center.
    const auto *loop = std::get_if<Polyline>(&world.scene[0].elements[0].data);
    ASSERT_TRUE(loop) << "Finalized element must be a single Polyline.";
    const auto [cx, cy] = calculatePolygonCentroid(*loop);
    EXPECT_NEAR(cx, 50.0, 0.05);
    EXPECT_NEAR(cy, 50.0, 0.05);
}

// An all-black mask (also: a shape with the default black fill) hides the element completely -
// the empty region must NOT flow into intersectWithMasks as "no mask" (identity).
TEST_F(MaskIntegrationTest, AllBlackMaskHidesElement)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="hide">
      <rect x="-10" y="-10" width="120" height="120"/>  <!-- no fill: SVG default is BLACK -->
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#hide)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    EXPECT_EQ(totalEntityArea(world), 0.0) << "Fully masked element must disappear.";
    EXPECT_EQ(countFinalEntities(world), 0u);
}

// The generic contract: ANY mask that reduces to an empty region hides the element completely,
// regardless of WHY it is empty. Here the <mask> has no children at all - the most direct case,
// and the one that proves "defined but empty" is distinct from "not defined" (the latter throws).
TEST_F(MaskIntegrationTest, EmptyMaskHidesElement)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="empty"/>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#empty)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    EXPECT_EQ(totalEntityArea(world), 0.0) << "Empty mask region must hide the element.";
    EXPECT_EQ(countFinalEntities(world), 0u);
}

// Soft paints (partial opacity / gray) cannot be represented exactly: they are thresholded at
// 50% effective luminance (with a stderr warning, not asserted here).
TEST_F(MaskIntegrationTest, SoftPaintsAreThresholdedAtFiftyPercent)
{
    // White circle at fill-opacity 0.4 -> effective 0.4 < 0.5 -> CUT: a hole appears.
    const std::string softCut = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="soft">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="white" fill-opacity="0.4"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#soft)"/>
</svg>)svg";
    const auto cutWorld = runMaskPipeline(softCut);
    const double exactArea = 100.0 * 100.0 - std::numbers::pi_v<double> * 20.0 * 20.0;
    EXPECT_NEAR(totalEntityArea(cutWorld), exactArea, 1.0)
      << "Effective luminance 0.4 < 0.5 must cut.";

    // Gray #808080 circle -> luminance ~0.502 >= 0.5 -> KEEP: no hole (it is inside the white
    // square anyway, so the region stays the full square).
    const std::string softKeep = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="soft">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="#808080"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#soft)"/>
</svg>)svg";
    const auto keepWorld = runMaskPipeline(softKeep);
    EXPECT_NEAR(totalEntityArea(keepWorld), 10000.0, 1e-6)
      << "Effective luminance ~0.502 >= 0.5 must keep (no hole).";
}

// A mask on a <g> resolves in the group's user space and applies to all children at once.
TEST_F(MaskIntegrationTest, GroupMaskAppliesToChildren)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs>
    <mask id="left">
      <rect x="0" y="0" width="50" height="100" fill="white"/>
    </mask>
  </defs>
  <g mask="url(#left)">
    <rect x="0" y="0" width="100" height="100"/>
    <rect x="100" y="0" width="100" height="100"/>
  </g>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // First square keeps x[0..50] (area 5000); second square lies entirely outside the white
    // region and must vanish.
    EXPECT_NEAR(totalEntityArea(world), 5000.0, 1e-6);
}

// Mask regions resolve in the referencing element's user space: an ancestor transform moves both
// the subject geometry AND the mask region together.
TEST_F(MaskIntegrationTest, MaskResolvesInReferencingElementSpace)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs>
    <mask id="half">
      <rect x="0" y="0" width="50" height="100" fill="white"/>
    </mask>
  </defs>
  <g transform="translate(100, 0)">
    <rect x="0" y="0" width="100" height="100" mask="url(#half)"/>
  </g>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // Subject spans world x[100..200]; mask keeps its user-space x[0..50] = world x[100..150].
    // If the region were NOT transformed, the intersection would be empty (area 0).
    EXPECT_NEAR(totalEntityArea(world), 5000.0, 1e-6);
}

// Element carrying BOTH clip-path and mask: both regions apply (intersection distributes).
TEST_F(MaskIntegrationTest, MaskAndClipCombine)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <clipPath id="c"><rect x="0" y="0" width="50" height="100"/></clipPath>
    <mask id="m"><rect x="25" y="0" width="100" height="100" fill="white"/></mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" clip-path="url(#c)" mask="url(#m)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // Clip keeps x[0..50], mask keeps x[25..100] -> surviving strip x[25..50], area 2500.
    EXPECT_NEAR(totalEntityArea(world), 2500.0, 1e-6);
}

// Document order decides overlapping mask paints (later wins), like compositing into an image.
TEST_F(MaskIntegrationTest, MaskPaintOrderIsRespected)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="order">
      <rect x="0" y="0" width="100" height="100" fill="black"/>
      <rect x="25" y="25" width="50" height="50" fill="white"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#order)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // Region = the white square only (black full cover was overwritten): area 50*50 = 2500.
    EXPECT_NEAR(totalEntityArea(world), 2500.0, 1e-6);
}

// Regression: <mask> OUTSIDE <defs> (valid SVG) used to leak its contents into the scene as
// phantom geometry. Mask contents must never render - they only reduce to a region.
TEST_F(MaskIntegrationTest, TopLevelMaskContentsNeverRender)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <mask id="m">
    <rect x="0" y="0" width="100" height="100" fill="white"/>
    <rect x="300" y="300" width="10" height="10" fill="white"/>  <!-- phantom candidate -->
  </mask>
  <rect x="0" y="0" width="100" height="100" mask="url(#m)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // Exactly the masked square: a phantom entity at (300,300) would add area 100.
    EXPECT_NEAR(totalEntityArea(world), 10000.0, 1e-6);
    EXPECT_EQ(countFinalEntities(world), 1u);
}

// Strokes inside masks are ignored (shape parsers produce fill geometry only): a black stroke
// must NOT cut, and the warning path must not corrupt geometry.
TEST_F(MaskIntegrationTest, StrokeInMaskIsIgnored)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="stroked">
      <rect x="0" y="0" width="100" height="100" fill="white" stroke="black" stroke-width="10"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#stroked)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    EXPECT_NEAR(totalEntityArea(world), 10000.0, 1e-6)
      << "Stroke geometry is unavailable; it must not cut the region.";
}

// Unresolvable fills (gradients, other named colors) are skipped with a warning, not guessed.
TEST_F(MaskIntegrationTest, UnresolvableFillIsSkipped)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="skipped">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="red"/>  <!-- unresolvable -> skipped -->
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#skipped)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    EXPECT_NEAR(totalEntityArea(world), 10000.0, 1e-6)
      << "Skipped paint must leave the region as the white square only.";
}

// A dangling mask reference while <mask> definitions exist is an error, consistent with missing
// clipPath ids.
TEST_F(MaskIntegrationTest, MissingMaskIdThrowsWhenDefsPresent)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="other"><rect x="0" y="0" width="10" height="10" fill="white"/></mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#nope)"/>
</svg>)svg";

    EXPECT_THROW(runMaskPipeline(svg), std::runtime_error);
}

// With no <mask> anywhere, the transformer short-circuits - the same contract as
// clipByDefsTransformer - so a dangling reference renders the element unmasked instead of
// throwing. (Pre-existing clip behavior, mirrored for masks.)
TEST_F(MaskIntegrationTest, DanglingMaskRefWithoutAnyDefsIsIgnored)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect x="0" y="0" width="100" height="100" mask="url(#nope)"/>
</svg>)svg";

    EXPECT_NO_THROW(runMaskPipeline(svg));
    const auto world = runMaskPipeline(svg);
    EXPECT_NEAR(totalEntityArea(world), 10000.0, 1e-6) << "Unresolved mask leaves the shape solid.";
}

// Regression: a <clipPath> with several shapes must clip by their UNION. Previously only the
// FIRST shape's group carried the clipPath id, so the rest silently never resolved (an L-shaped
// two-rect clipPath clipped to a single rect: area 5000 instead of 7500).
TEST_F(MaskIntegrationTest, MultiShapeClipPathClipsByUnion)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <clipPath id="L">
      <rect x="0" y="0" width="50" height="100"/>
      <rect x="0" y="50" width="100" height="50"/>
    </clipPath>
  </defs>
  <g clip-path="url(#L)">
    <rect x="0" y="0" width="100" height="100"/>
  </g>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    // L-shape: 50*100 + 50*100 - 50*50 (overlap) = 7500.
    EXPECT_NEAR(totalEntityArea(world), 7500.0, 1e-6);
}

// --- fill="none" paint policy (issue/fill_none) -----------------------------------------------

// Regression: a stroke-only rim circle (fill="none") drawn over a mask-punched hole used to be
// solidified and plug the hole - the plate gained mass exactly where the void should be, and
// every downstream mass/CoM integral shifted. fill="none" shapes paint nothing and are dropped
// entirely, so the hole stays open.
TEST_F(MaskIntegrationTest, NoneFillRimCircleDoesNotPlugMaskHole)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="hole">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="black"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#hole)"/>
  <circle cx="50" cy="50" r="19" fill="none" stroke="#4a5664" stroke-width="1.2"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    SCOPED_TRACE("r=19 stroke-only rim circle concentric with the r=20 mask hole.");
    // Plate minus the full r=20 hole. A solidified rim would union into the plate and shrink
    // the effective void to r=19, raising the area by pi*(20^2 - 19^2) ~ 123 - far outside
    // the tolerance below.
    const double exactArea = 100.0 * 100.0 - std::numbers::pi_v<double> * 20.0 * 20.0;
    EXPECT_NEAR(totalEntityArea(world), exactArea, 1.0);
}

// fill="none" inside a <mask> paints nothing either: it must not punch a hole (black would)
// nor keep anything (white would). Pinned end to end here; collectMaskPaints resolves it.
TEST_F(MaskIntegrationTest, NoneFillMaskChildPaintsNothing)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <mask id="noop">
      <rect x="0" y="0" width="100" height="100" fill="white"/>
      <circle cx="50" cy="50" r="20" fill="none"/>
    </mask>
  </defs>
  <rect x="0" y="0" width="100" height="100" mask="url(#noop)"/>
</svg>)svg";

    const auto world = runMaskPipeline(svg);
    SCOPED_TRACE("Mask contains a fill='none' circle where a cut would go.");
    EXPECT_NEAR(totalEntityArea(world), 100.0 * 100.0, 1e-6)
      << "The fill='none' mask child must paint nothing: no hole, full plate.";
}

} // namespace Test
