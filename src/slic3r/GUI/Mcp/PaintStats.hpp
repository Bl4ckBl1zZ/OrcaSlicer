#pragma once

// What is painted where, as object_paint's rule form and object_paint_stats reply: per state the area, the share of the
// surface, the triangle count and the bounding boxes; the connected painted regions; the painted facets.

#include "PaintSelector.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/FacetPaint.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp { namespace Paint {

// The painting channel of object_paint's type (supports, seam, color, fuzzy_skin), and back.
FacetPaint::Channel channel_of(const std::string& type);
const char*         channel_type(FacetPaint::Channel channel);

// A state as the replies name it: supports and seam "enforce" and "block", fuzzy skin "fuzzy", color "filament_<n>"
// (the filament slot, from 1), and "none".
std::string state_name(FacetPaint::Channel channel, EnforcerBlockerType state);
// The state `value` names, a state_name() of `channel`, checked against the project's `filaments` slots for color.
// Throws ToolFailure (invalid_argument) naming `what` for a name the channel has no state of.
EnforcerBlockerType parse_state(FacetPaint::Channel channel, const nlohmann::json& value, const char* what, int filaments);

// {"<state>": {area_mm2, fraction, triangles, box (world frame), box_object}} for each painted state.
nlohmann::json states_json(FacetPaint::Channel channel, const FacetPaint::Stats& stats);

// The connected painted regions of one channel of one part, largest first, at most `limit`: [{state, area_mm2,
// triangles, box, box_object, centroid, mean_normal, flatness}], world frame but for box_object. `total` gets how many
// there are.
nlohmann::json regions_json(const PaintTarget& target, FacetPaint::Channel channel, std::size_t limit, std::size_t& total);

// The facets of the part's mesh painted (wholly or in part) in each state, at most `limit` ids per state:
// {"<state>": {count, ids, truncated}}.
nlohmann::json facets_json(const PaintTarget& target, FacetPaint::Channel channel, std::size_t limit);

// {min, max} to 0.001 mm, or null for an empty box.
nlohmann::json box_json(const BoundingBoxf3& box);

}}}} // namespace Slic3r::GUI::Mcp::Paint
