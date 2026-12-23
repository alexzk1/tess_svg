#pragma once

#include "util_helpers.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <system_error>

/// @brief Parsing of SVG paint specifications used to reduce <mask> contents to geometry.
///
/// Only SOLID colors can be reduced to a keep/cut decision: luminance masks multiply the color's
/// luminance by its alpha, so anything resolvable to a single (luminance, alpha) pair is either a
/// hard paint (pure black/white at full opacity - exact) or a soft one (thresholded at 50% by the
/// caller). Gradients, patterns, named colors beyond white/black and `currentColor` are
/// unresolvable here and reported as such.
namespace svg_color {

/// @brief Luminance of a solid color per the SVG 1.1 mask formula: 0.2126*R + 0.7152*G + 0.0722*B
/// with channels normalized to [0, 1].
[[nodiscard]]
inline double luminance(double r, double g, double b)
{
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}

namespace detail {

/// @brief Parses one hex channel: single digit for #rgb (0xF -> 255), digit pair for #rrggbb.
[[nodiscard]]
inline std::optional<double> parseHexChannel(const std::string &hex, std::size_t index,
                                             bool threeDigits)
{
    int value = 0;
    const char *first = hex.data() + (threeDigits ? index : 2 * index);
    const std::size_t count = threeDigits ? 1u : 2u;
    for (std::size_t i = 0; i < count; ++i)
    {
        int digit = 0;
        const auto res = std::from_chars(first + i, first + i + 1, digit, 16);
        if (res.ec != std::errc{} || res.ptr != first + i + 1)
        {
            return std::nullopt;
        }
        value = value * 16 + digit;
    }
    return static_cast<double>(value * (threeDigits ? 17 : 1)) / 255.0; // 0xF -> 255
}

/// @brief Parses rgb(r,g,b): channels as 0..255 numbers or percentages, separated by commas
/// and/or whitespace.
[[nodiscard]]
inline std::optional<double> parseRgbFunction(const std::string &v)
{
    std::string body = v.substr(4); // Past "rgb("
    if (!body.ends_with(')'))
    {
        return std::nullopt;
    }
    body.pop_back();

    std::array<double, 3> channels = {0.0, 0.0, 0.0};
    std::size_t found = 0;
    std::size_t pos = 0;
    while (found < channels.size() && pos < body.size())
    {
        while (pos < body.size() && (body[pos] == ',' || body[pos] == ' '))
        {
            ++pos;
        }
        double value = 0.0;
        const auto res = std::from_chars(body.data() + pos, body.data() + body.size(), value);
        if (res.ec != std::errc{})
        {
            return std::nullopt;
        }
        bool isPercent = false;
        const char *next = res.ptr;
        if (next < body.data() + body.size() && *next == '%')
        {
            isPercent = true;
            ++next;
        }
        channels.at(found) = isPercent ? (value / 100.0) : (value / 255.0);
        ++found;
        pos = static_cast<std::size_t>(next - body.data());
    }
    if (found != 3)
    {
        return std::nullopt;
    }
    return luminance(channels[0], channels[1], channels[2]);
}

} // namespace detail

/// @brief Parses `#rgb`, `#rrggbb`, `rgb(r,g,b)` and the `white`/`black` keywords.
/// @return Luminance in [0, 1] for a solid color, or std::nullopt when the value is not a
/// resolvable solid color (gradients, other named colors, empty, malformed, ...).
/// @note Attribute VALUES keep their original case in this codebase (only names are lowercased),
/// so the value is lowercased here before comparison/parsing.
[[nodiscard]]
inline std::optional<double> parseSolidLuminance(const std::string &value)
{
    const std::string v = toLower(value);

    if (v == "white")
    {
        return 1.0;
    }
    if (v == "black")
    {
        return 0.0;
    }

    if (v.starts_with('#'))
    {
        const std::string hex = v.substr(1);
        const bool threeDigits = (hex.size() == 3u);
        if (!threeDigits && hex.size() != 6u)
        {
            return std::nullopt;
        }
        const auto pr = detail::parseHexChannel(hex, 0, threeDigits);
        const auto pg = detail::parseHexChannel(hex, 1, threeDigits);
        const auto pb = detail::parseHexChannel(hex, 2, threeDigits);
        if (!pr || !pg || !pb)
        {
            return std::nullopt;
        }
        return luminance(*pr, *pg, *pb);
    }

    if (v.starts_with("rgb("))
    {
        return detail::parseRgbFunction(v);
    }

    return std::nullopt;
}

/// @brief `none` paint (SVG paints nothing), case-insensitive.
[[nodiscard]]
inline bool isNonePaint(const std::string &value)
{
    return toLower(value) == "none";
}

/// @brief Parses an opacity-like attribute (`opacity`, `fill-opacity`, `stroke-opacity`).
/// @param fallback Returned for missing/empty/malformed values (SVG default: 1).
/// @return Opacity clamped to [0, 1].
[[nodiscard]]
inline double parseOpacity(const std::string &value, double fallback = 1.0)
{
    if (value.empty())
    {
        return fallback;
    }
    double parsed = 0.0;
    const auto res = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (res.ec != std::errc{})
    {
        return fallback;
    }

    return std::clamp(parsed, 0.0, 1.0);
}

} // namespace svg_color
