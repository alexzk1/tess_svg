#pragma once

#include "GlDefs.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string>
#include <vector>

/// @brief Signed (shoelace) area of a closed ring: positive for counter-clockwise winding,
/// negative for clockwise. Single source of truth for ring orientation decisions - do not keep
/// private shoelace variants with divergent sign conventions around.
inline double signedRingArea(const Polyline &ring)
{
    double sum = 0.0;
    for (std::size_t i = 0, n = ring.size(); i < n; ++i)
    {
        const auto &a = ring[i];
        const auto &b = ring[(i + 1) % n];
        sum += static_cast<double>(a.x()) * static_cast<double>(b.y())
               - static_cast<double>(b.x()) * static_cast<double>(a.y());
    }
    return sum * 0.5;
}

inline std::string toLower(std::string src)
{
    std::transform(src.begin(), src.end(), src.begin(), ::tolower);
    return src;
}

template <typename taType>
void appendVectors(std::vector<taType> &appendTo, std::vector<taType> what)
{
    appendTo.insert(appendTo.end(), std::make_move_iterator(what.begin()),
                    std::make_move_iterator(what.end()));
}
