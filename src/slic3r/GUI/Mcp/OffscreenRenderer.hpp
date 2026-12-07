#pragma once

// The GL side of view_render: a picture drawn into a framebuffer of its own in the 3D views' context, with a camera
// of its own (RenderCamera), so that neither the user's view nor what the window shows changes. The editor pass draws
// the plate's parts from the Prepare view's volumes, in plain colours a picture reads well in, with a painted channel
// or the overhangs over them; the preview pass (PreviewRenderer.hpp) draws the plate's toolpaths. UI thread.

#include "RenderCamera.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Point.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"

#include <nlohmann/json.hpp>
#include <wx/image.h>

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

class GLVolume;
class Model;

namespace GUI {

class GLCanvas3D;
class PartPlateList;

namespace Mcp {

// The picture's background, and its colour as "#RRGGBB".
extern const ColorRGBA kRenderBackground;
std::string hex_color(const ColorRGBA& color);

// A width x height framebuffer in `canvas`'s GL context, bound, cleared to kRenderBackground and with depth testing
// on, for as long as the object lives; the GL state the canvas had comes back when it goes. Refuses (ToolFailure)
// when the canvas has no context yet or the driver has no framebuffer objects.
class OffscreenTarget
{
public:
    OffscreenTarget(GLCanvas3D& canvas, int width, int height);
    ~OffscreenTarget();
    OffscreenTarget(const OffscreenTarget&)            = delete;
    OffscreenTarget& operator=(const OffscreenTarget&) = delete;

    // What was drawn, top row first.
    wxImage read();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// The plate `plate` (its bed rectangle, z 0) with a 10 mm grid from `origin`, every fifth line bold, a border and
// the axes at the origin: X red, Y green, Z blue. Seen from below, only its lines. bed_legend() says so.
void           draw_bed(const RenderCamera& camera, const BoundingBoxf3& plate, const Vec3d& origin);
nlohmann::json bed_legend();

// What the editor pass draws, of a plate.
struct EditorOptions
{
    int         plate    = 0;
    std::string color_by = "filament"; // filament, object or type
    bool        show_modifiers = true; // modifiers, negative parts, support blockers and enforcers, translucent
    // The targets the call names, or null for all; with highlight they are drawn orange among the others, else alone.
    const Ops::Targets* targets   = nullptr;
    bool                highlight = false;
};

// The editor pass: the plate's volumes of `canvas` (the Prepare view), gathered at construction, drawn by draw().
class EditorPass
{
public:
    EditorPass(GLCanvas3D& canvas, Model& model, PartPlateList& plates, const EditorOptions& options);

    // The parts drawn, or with targets the targets' parts: what the camera frames without a zoom.
    const BoundingBoxf3& content() const { return m_content; }
    // Every instance drawn, by (object, instance), its parts' box.
    const std::map<std::pair<int, int>, BoundingBoxf3>& instance_boxes() const { return m_instances; }
    // Draws the volumes, opaque ones first, then the translucent ones back to front; the legend's colours by name.
    nlohmann::json draw(const RenderCamera& camera, const std::vector<ColorRGBA>& filament_colors);

private:
    struct Item
    {
        GLVolume* volume;
        ColorRGBA color;
        bool      translucent;
        double    depth;
    };
    Model&                                       m_model;
    EditorOptions                                m_options;
    std::vector<Item>                            m_items;
    BoundingBoxf3                                m_content;
    std::map<std::pair<int, int>, BoundingBoxf3> m_instances;
    nlohmann::json                               m_colors = nlohmann::json::object();
};

// The overlays drawn over the editor pass's parts, flat and pulled towards the eye so they win over the surface they
// lie on: a paint channel's painted facets (support_paint, seam_paint, color_paint, fuzzy_skin_paint) in the colours
// the gizmos use, or overhang: the faces within `overhang_deg` of facing straight down. Of the instances in
// `instances`. Returns the overlay's legend.
nlohmann::json draw_part_overlay(const std::string& overlay, double overhang_deg, const RenderCamera& camera, const Model& model,
                                 const std::map<std::pair<int, int>, BoundingBoxf3>& instances, const std::vector<ColorRGBA>& filament_colors);

// Where each of `instances` is in the picture: [{object, object_id, instance, instance_id, name, pixel (its box's
// centre), pixel_box [u0, v0, u1, v1], in_picture}], those behind the eye left out.
nlohmann::json objects_in_view(const Model& model, const RenderCamera& camera, const std::map<std::pair<int, int>, BoundingBoxf3>& instances);

}}} // namespace Slic3r::GUI::Mcp
