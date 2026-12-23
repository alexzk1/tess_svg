#pragma once

#include "GlDefs.h"
#include "Tesselate.h"
#include "util_helpers.h"

#include <pugixml.hpp>

#include <concepts>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

template <typename T>
concept HasAttributesMap = requires(T t) {
    t.attributes;
    {
        t.attributes.find(std::declval<std::string>())
    } -> std::same_as<decltype(t.attributes.end())>;
};

/// @brief SVG viewbox.
struct SvgViewBox
{
    float left;
    float top;
    float width;
    float height;
};

/// @brief Prepared SVG. Each element is converted into polygon and translated into World space.
/// It is produced by SvgProcessor.
struct ParsedSvgElement
{
    /// @brief Current data present in this object. Data changes when object flows through
    /// processing chain.
    using GeometricalData = std::variant<std::monostate, Loops, Polyline>;

    /// @brief Attributes setter.
    /// Ensures all attribute names are lowercased.
    /// If it is missing ID then sets it to element name.
    void setAttributes(const pugi::xml_node &node)
    {
        attributes.clear();

        for (auto attr = node.attributes_begin(); attr != node.attributes_end(); attr++)
        {
            attributes[std::string(toLower(attr->name()))] = std::string(attr->as_string());
        }
        const auto it = attributes.find("id");
        if (it == attributes.end())
        {
            attributes["id"] = node.name();
        }
    }

    /// @brief Given ID of the SVG element if any.
    /// @returns Original `id` of the SVG element.
    /// @throws If attribut ID was not set.
    [[nodiscard]]
    const std::string &id() const
    {
        const auto it = attributes.find("id");
        if (it != attributes.end()) [[likely]]
        {
            return it->second;
        }
        throw std::runtime_error("Attribute `id` was not found.");
    }

    [[nodiscard]]
    bool isEmpty() const noexcept
    {
        return std::holds_alternative<std::monostate>(data);
    }

    /// @brief Checks if it is final resul data i.e. it is bounding polygon in World coordinates.
    [[nodiscard]]
    bool isFinal() const noexcept
    {
        return std::holds_alternative<Polyline>(data);
    }

    /// @brief Access to final data if any.
    /// @returns Reference to final data if any or to empty data container otherwise.
    [[nodiscard]]
    const Polyline &finalData() const noexcept
    {
        static const Polyline kNothing;
        if (const auto *p = std::get_if<Polyline>(&data))
        {
            return *p;
        }
        return kNothing;
    }

    /// @brief name=value attributes from original element (`rect`, `path` etc.) in SVG.
    std::map<std::string, std::string> attributes;

    /// @brief Current geometrical data of this object.
    GeometricalData data{std::monostate{}};

    /// @brief Effective transform of this element in World space: ancestors' transforms composed
    /// with the element's own `transform` attribute. Geometry in @ref data lives in World space;
    /// clip masks referenced by this element must be transformed by it as well (SVG 1.1:
    /// clipPathUnits="userSpaceOnUse" resolves clip contents in the user space of the element
    /// referencing the clipPath).
    GlVertex::trans_matrix_t worldTransform = GlVertex::getIdentity();
};

static_assert(HasAttributesMap<ParsedSvgElement>);

using ParsedSvgElements = std::vector<ParsedSvgElement>;

/// @brief Represents named SVG group.
struct SvgGroup
{
    /// @brief Attributes setter.
    /// Ensures all attribute names are lowercased.
    /// If it is missing ID then sets it to element name.
    void setAttributes(const pugi::xml_node &node)
    {
        attributes.clear();

        for (auto attr = node.attributes_begin(); attr != node.attributes_end(); attr++)
        {
            attributes[std::string(toLower(attr->name()))] = std::string(attr->as_string());
        }
        const auto it = attributes.find("id");
        if (it == attributes.end())
        {
            attributes["id"] = node.name();
        }
    }

    /// @brief ID of the SVG group if any.
    /// @returns Original `id` of the SVG group or it's given id.
    /// @note Id can be declared in SVG or automatically assigned for "fake C++ groups".
    [[nodiscard]]
    const std::string &id() const
    {
        const auto it = attributes.find("id");
        if (it != attributes.end())
        {
            return it->second;
        }
        if (!id_.empty())
        {
            return id_;
        }
        static const std::string kDefName = "group_";
        return kDefName;
    }

    /// @brief Clones all fields except elements.
    [[nodiscard]]
    SvgGroup cloneNoElements() const
    {
        return {id_, {}, attributes, worldTransform};
    }

    std::string id_;
    ParsedSvgElements elements;
    /// @brief name=value attributes from original element `g` in SVG.
    std::map<std::string, std::string> attributes;
    /// @brief User space of this group in World coordinates: ancestors' transforms composed with
    /// the group's own `transform` attribute. Clip masks referenced by the group itself (or from
    /// inside it) resolve in this space, not in each child element's space.
    GlVertex::trans_matrix_t worldTransform = GlVertex::getIdentity();
};

static_assert(HasAttributesMap<SvgGroup>);

/// @brief All SVG groups (single root element becomes 1 group with 1 element) and geometrical data
/// from <defs>.
struct SvgWorld
{
    /// @brief Scene geometrical objects translated to world space or final world space contour(s).
    std::vector<SvgGroup> scene;
    /// @brief <defs> geometrical objects.
    std::vector<SvgGroup> defs;
    /// @brief <mask> contents reduced to polygonal regions: id -> islands (outer ring + holes),
    /// still in the mask's definition space. Elements/groups referencing a mask by url(#id) are
    /// intersected with these islands (transformed into the referencing element's user space) -
    /// the same resolution flow as clip paths. Produced at parse time by SvgProcessor; masks never
    /// render as scene geometry.
    std::unordered_map<std::string, std::vector<Loops>> masks;
    /// @brief ViewBox contained into original SVG (if any).
    std::optional<SvgViewBox> viewBox{std::nullopt};

    void reset()
    {
        scene.clear();
        defs.clear();
        masks.clear();
        viewBox = std::nullopt;
    }
};

/// @brief Makes final transformation of the groups and produces bounding polygon(s) in World
/// coordinates.
/// @note 1 SVG usually represents 1 "world object", however prev steps could decompose single SVG
/// into multiply geometrical sub-objects. Each of them will be passed to Tesselate::process() and
/// produce own output value. Join of all outputs equals to perimeter of original SVG.
inline void finalizeGroupsContours(std::vector<SvgGroup> &groups)
{
    for (SvgGroup &g : groups)
    {
        for (auto &elem : g.elements)
        {
            if (auto *pd = std::get_if<Loops>(&elem.data))
            {
                Tesselate ts;
                elem.data = ts.process(*pd, TessMode::Contours);
                continue;
            }
            throw std::runtime_error("Invalid input to finilazer.");
        }
    }
}
