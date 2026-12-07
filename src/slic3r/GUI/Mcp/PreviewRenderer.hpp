#pragma once

// view_render's preview pass: a plate's toolpaths drawn by a libvgcode viewer of its own, loaded from the plate's
// slice result for the one picture, so that the Preview tab's viewer, its legend, layer slider and visibility are
// left as they are. Drawn into an OffscreenTarget (OffscreenRenderer.hpp), whose GL context must be current from
// construction to destruction. UI thread.

#include "RenderCamera.hpp"

#include "libslic3r/BoundingBox.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace libvgcode {
class Viewer;
}

namespace Slic3r {

class GLVolumeCollection;
struct GCodeProcessorResult;

namespace GUI {

class Plater;

namespace Mcp {

// The plate's slice result, which the preview pass draws. Refuses (ToolFailure) as plate_slice_stats does: no FFF
// printer, slicing in progress, no up-to-date slice, or only a sliced 3MF's totals.
const GCodeProcessorResult& preview_result(Plater& plater, int plate);

// What the preview pass draws, of a plate.
struct PreviewOptions
{
    int         plate = 0;
    std::string view_type;      // a name of GCodeViewer::view_type_to_config_name(); empty is the line type
    bool        silent = false; // the silent-mode time estimate
    std::optional<std::pair<int, int>> layer_range; // [first, last], 1-based; default all
    // Legend rows shown (true) or hidden (false), keyed as view_set's legend; null keeps the viewer's defaults.
    const nlohmann::json* legend      = nullptr;
    bool                  show_shells = false; // the sliced objects, translucent, as the Preview's shells
};

class PreviewPass
{
public:
    // Loads the viewer and applies `options`. Throws ToolFailure on a bad view type, legend key, time mode or layer range.
    PreviewPass(Plater& plater, const GCodeProcessorResult& result, const PreviewOptions& options);
    ~PreviewPass();
    PreviewPass(const PreviewPass&)            = delete;
    PreviewPass& operator=(const PreviewPass&) = delete;

    // The visible toolpaths' extrusions: what the camera frames without a zoom; empty when none are visible.
    const BoundingBoxf3& content() const { return m_content; }
    // The shells drawn, when asked for.
    BoundingBoxf3 shells_box() const;
    // Draws the toolpaths, then the shells over them.
    void draw(const RenderCamera& camera);
    // The legend as the Preview's shows it: {view_type, rows ([{key, color, time_s, visible}] of feature types or
    // filaments) or range {min, max, values: [{value, color}]}, options: [{key, color}] shown}.
    nlohmann::json legend() const;
    // {count, first, last (1-based), z: [first's, last's]}.
    nlohmann::json layers() const;

private:
    struct ViewerDeleter
    {
        void operator()(libvgcode::Viewer* viewer) const;
    };
    std::unique_ptr<libvgcode::Viewer, ViewerDeleter> m_viewer;
    std::unique_ptr<GLVolumeCollection>               m_shells;
    BoundingBoxf3                                     m_content;
    std::size_t                                       m_first_layer = 0;
    std::size_t                                       m_last_layer  = 0;
};

}}} // namespace Slic3r::GUI::Mcp
