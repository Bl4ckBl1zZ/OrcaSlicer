// view_render, of the place View and windows: a picture of a plate drawn offscreen with a camera of its own, the
// editor's parts (OffscreenRenderer.hpp) or the Preview's toolpaths (PreviewRenderer.hpp), so that neither the
// user's camera nor what the window shows changes. The reply gives the camera's matrices, which turn a pixel of the
// picture back into a ray, and where each object is in the picture. window_screenshot captures what the window shows
// instead, and view_set points the user's own view.

#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpTargets.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/OffscreenRenderer.hpp"
#include "slic3r/GUI/Mcp/PreviewRenderer.hpp"
#include "slic3r/GUI/Mcp/RenderCamera.hpp"
#include "slic3r/GUI/Mcp/ScreenCapture.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libvgcode/include/Types.hpp"

#include <wx/gdicmn.h>
#include <wx/image.h>

#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem/path.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

namespace fs = boost::filesystem;

std::string base64(const std::string& bytes)
{
    namespace b64 = boost::beast::detail::base64;
    std::string out(b64::encoded_size(bytes.size()), '\0');
    out.resize(b64::encode(out.data(), bytes.data(), bytes.size()));
    return out;
}

// The arguments that only one view reads.
const char* const kEditorOnly[]  = {"color_by", "overlay", "overhang_deg", "show_modifiers", "highlight"};
const char* const kPreviewOnly[] = {"view_type", "time_mode", "layer_range", "legend", "show_shells"};

// The 3D views share one GL context; the Prepare view is the one drawn first.
GLCanvas3D& context_canvas(Plater& plater)
{
    for (GLCanvas3D* canvas : {plater.get_view3D_canvas3D(), plater.get_preview_canvas3D()})
        if (canvas != nullptr && canvas->is_initialized())
            return *canvas;
    throw ToolFailure("The 3D view has not been drawn yet; show it once (view_set {\"tab\": \"prepare\"}) and call again");
}

// Points the camera at `frame` as the call asks; fits it to the frame without a zoom, and sets its depth range to
// hold `depth` and the frame.
void aim(RenderCamera& camera, const json& args, const BoundingBoxf3& frame, std::vector<Vec3d> depth)
{
    const CameraRequest request = read_camera(args.value("camera", json()), frame.center(), camera);
    camera.look_at              = request.look_at.value_or(frame.center());
    const std::vector<Vec3d> corners = box_corners(frame);
    if (request.zoom) {
        camera.zoom = *request.zoom;
        camera.update();
    } else {
        camera.fit(corners);
    }
    depth.insert(depth.end(), corners.begin(), corners.end());
    camera.set_depth_range(depth);
}

// The picture, in `full`, and the reply's fields.
json render(const json& args, ToolContext& ctx, wxImage& full)
{
    const std::string view = arg_string(args, "view", "editor");
    for (const char* key : view == "editor" ? kPreviewOnly : kEditorOnly)
        if (args.contains(key))
            throw ToolFailure(std::string(key) + " is for view " + (view == "editor" ? "preview" : "editor"));
    int width = 1024, height = 768;
    if (args.contains("size")) {
        const json& size = args["size"];
        if (size.size() != 2 || !size[0].is_number_integer() || !size[1].is_number_integer())
            throw ToolFailure("size must be [width, height] in pixels");
        width  = size[0].get<int>();
        height = size[1].get<int>();
        if (width < 64 || height < 64 || width > 4096 || height > 4096)
            throw ToolFailure("size must be from 64 to 4096 pixels a side");
    }
    std::optional<std::pair<int, int>> layer_range;
    if (args.contains("layer_range")) {
        const json& range = args["layer_range"];
        if (range.size() != 2 || !range[0].is_number_integer() || !range[1].is_number_integer())
            throw ToolFailure("layer_range must be [first, last], 1-based");
        layer_range = std::make_pair(range[0].get<int>(), range[1].get<int>());
    }

    json info = ctx.run_ui([&]() -> json {
        Plater&        plater = ui_plater();
        PartPlateList& plates = plater.get_partplate_list();
        const int      plate  = arg_int(args, "plate", plates.get_curr_plate_index());
        if (plate >= plates.get_plate_count())
            throw ToolFailure(no_such_plate(plate, plates.get_plate_count()));
        Model&     model      = plater.model();
        PartPlate& part_plate = *plates.get_plate(plate);
        std::optional<Targets> targets;
        if (names_targets(args)) {
            const Ops::Outcome<Targets> found = resolve_targets(model, nullptr, args, kObjects | kInstances | kParts, false);
            if (!found)
                throw refused(found.refusal());
            targets = found.value();
        }
        const GCodeProcessorResult* result = view == "preview" ? &preview_result(plater, plate) : nullptr;
        GLCanvas3D*                 prepare = plater.get_view3D_canvas3D();
        if (prepare == nullptr)
            throw ToolFailure("The 3D view is not available");

        EditorOptions editor;
        editor.plate          = plate;
        editor.color_by       = arg_string(args, "color_by", "filament");
        editor.show_modifiers = view == "editor" && arg_bool(args, "show_modifiers", true);
        editor.targets        = targets ? &*targets : nullptr;
        editor.highlight      = arg_bool(args, "highlight", false);
        const bool show_bed   = arg_bool(args, "show_bed", true);

        BoundingBoxf3 bed = part_plate.get_bounding_box(false);
        bed.min.z() = bed.max.z() = 0.;
        const Vec3d origin = part_plate.get_origin();

        RenderCamera camera;
        camera.width  = width;
        camera.height = height;
        // The target makes the GL context current; the passes are made after it and go before it.
        OffscreenTarget target(context_canvas(plater), width, height);
        EditorPass      parts(*prepare, model, plates, editor);
        std::unique_ptr<PreviewPass> toolpaths;
        json            out{{"view", view}, {"plate", plate}, {"width", width}, {"height", height}};
        json            legend = json::object();
        if (view == "editor") {
            aim(camera, args, parts.content().defined ? parts.content() : bed, box_corners(bed));
            if (show_bed)
                draw_bed(camera, bed, origin);
            legend["parts"] = parts.draw(camera, plater.get_extruders_colors());
            if (args.contains("overlay"))
                legend["overlay"] = draw_part_overlay(arg_string(args, "overlay"), arg_double(args, "overhang_deg", 45.), camera,
                                                      model, parts.instance_boxes(), plater.get_extruders_colors());
        } else {
            PreviewOptions preview;
            preview.plate       = plate;
            preview.view_type   = arg_string(args, "view_type");
            preview.silent      = arg_string(args, "time_mode") == "silent";
            preview.layer_range = layer_range;
            preview.legend      = args.contains("legend") ? &args["legend"] : nullptr;
            preview.show_shells = arg_bool(args, "show_shells", false);
            toolpaths           = std::make_unique<PreviewPass>(plater, *result, preview);
            // Named targets frame their parts; else the toolpaths shown, or the plate when none are.
            const BoundingBoxf3& frame = targets && parts.content().defined ? parts.content() :
                                         toolpaths->content().defined       ? toolpaths->content() : bed;
            std::vector<Vec3d> depth = box_corners(bed);
            for (const BoundingBoxf3& box : {toolpaths->content(), toolpaths->shells_box()})
                if (box.defined)
                    for (const Vec3d& corner : box_corners(box))
                        depth.push_back(corner);
            aim(camera, args, frame, std::move(depth));
            if (show_bed)
                draw_bed(camera, bed, origin);
            toolpaths->draw(camera);
            legend["toolpaths"] = toolpaths->legend();
            out["layers"]       = toolpaths->layers();
        }
        if (show_bed)
            legend["bed"] = bed_legend();
        full                   = target.read();
        out["camera"]          = camera.to_json();
        out["objects_in_view"] = objects_in_view(model, camera, parts.instance_boxes());
        out["legend"]          = std::move(legend);
        return out;
    });

    // Writing and scaling run off the UI thread.
    fs::path path;
    if (args.contains("save_path")) {
        std::string err;
        auto        resolved = resolve_output_path(arg_string(args, "save_path"), arg_bool(args, "overwrite", false), err);
        if (!resolved)
            throw ToolFailure(err);
        path = *resolved;
    } else {
        path = timestamped_path(output_dir(), "render", ".png");
    }
    if (!full.SaveFile(from_path(path), wxBITMAP_TYPE_PNG))
        throw ToolFailure("Could not write " + path_to_utf8(path));
    info["path"] = path_to_utf8(path);
    return info;
}

} // namespace

void register_view_render_tools(CommandCatalog& catalog)
{
    std::vector<std::string> view_types;
    for (int i = 0; i < int(libvgcode::EViewType::COUNT); ++i)
        if (std::string name = GCodeViewer::view_type_to_config_name(libvgcode::EViewType(i)); !name.empty())
            view_types.push_back(std::move(name));

    json camera = {
        {"type", "object"},
        {"properties",
         {{"camera", enum_prop({"iso", "top", "bottom", "front", "rear", "left", "right"}, "Direction, as `view_set`'s camera (default iso).")},
          {"elevation", prop("number", "Degrees above the bed's plane, -90 to 90; with azimuth, in place of camera.")},
          {"azimuth", prop("number", "Degrees around Z: 0 looks from +X, -90 from the front (-Y).")},
          {"position", array_prop({{"type", "number"}}, "`[x, y, z]` mm the eye looks from, towards `look_at`; sets the direction.")},
          {"look_at", array_prop({{"type", "number"}}, "`[x, y, z]` mm to look at; default the middle of what is framed.")},
          {"orbit", array_prop({{"type", "number"}}, "`[yaw, pitch]` degrees from the direction, as `view_set` turns it.")},
          {"zoom", {{"type", "number"}, {"exclusiveMinimum", 0},
                    {"description", "Picture pixels per mm at `look_at`'s depth (everywhere, if ortho); default fits what is framed."}}},
          {"type", enum_prop({"perspective", "ortho"}, "Projection, as the reply's camera gives it.")},
          {"projection", enum_prop({"perspective", "orthographic"}, "Projection, as `view_set` names it. Default ortho for an "
                                                                    "axis direction, else perspective.")}}},
        {"description", "The picture's own camera; the user's is neither read nor moved. The reply's camera may be passed back."}};

    NativeCommand render_view = inspect_tool(
        "view_render", L("Render the view"),
        "Draw a plate offscreen with a camera of its own and return the picture, downscaled to `max_dim` on the long edge, "
        "plus the full-size PNG written to `save_path` (or the session's output folder). The window and the user's camera "
        "do not change. view editor draws the plate's parts in plain colours (color_by), modifiers translucent, with "
        "optionally a paint channel or the overhangs over them; named targets are framed and drawn alone, or orange among "
        "the rest with highlight. view preview draws the plate's toolpaths from its up-to-date slice with the Preview's "
        "view_type, legend rows and layer_range, and leaves the Preview tab as it is. Reply: camera (`app_state`'s camera "
        "fields with up, near, far and the row-major view_matrix and projection_matrix, which map a pixel back to a ray: u right, "
        "v down from the top-left corner), objects_in_view (each instance's pixel and pixel_box), the legend of the "
        "colours drawn, layers (preview) and path. To capture what the window shows, `window_screenshot`.",
        with_targets(
            object_schema({{"view", enum_prop({"editor", "preview"}, "The parts (default) or the sliced toolpaths.")},
                           {"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index; default the current plate."}}},
                           {"camera", camera},
                           {"size", array_prop({{"type", "integer"}}, "`[width, height]` pixels, 64 to 4096 (default `[1024, 768]`).")},
                           {"color_by", enum_prop({"filament", "object", "type"}, "Editor: the parts' colours (default filament).")},
                           {"overlay", enum_prop({"support_paint", "seam_paint", "color_paint", "fuzzy_skin_paint", "overhang"},
                                                 "Editor: drawn over the parts.")},
                           {"overhang_deg", {{"type", "number"}, {"minimum", 0}, {"maximum", 90},
                                             {"description", "Editor, overlay overhang: faces within this angle of facing down (default 45)."}}},
                           {"show_modifiers", prop("boolean", "Editor: modifiers, negative parts and support blockers and enforcers (default true).")},
                           {"highlight", prop("boolean", "Editor: draw the named targets orange among the rest, rather than alone.")},
                           {"show_bed", prop("boolean", "The plate with a 10 mm grid and the axes (default true).")},
                           {"show_shells", prop("boolean", "Preview: the sliced objects, translucent.")},
                           {"view_type", enum_prop(view_types, "Preview: the color scheme (default feature type).")},
                           {"time_mode", enum_prop({"normal", "silent"}, "Preview: the time estimate the legend gives.")},
                           {"layer_range", array_prop({{"type", "integer"}}, "Preview: `[first, last]` layers, 1-based.")},
                           {"legend", {{"type", "object"}, {"additionalProperties", {{"type", "boolean"}}},
                                       {"description", "Preview: legend rows shown (true) or hidden (false), keyed as `view_set`'s legend."}}},
                           {"max_dim", {{"type", "integer"}, {"minimum", 256}, {"maximum", 2000}, {"description", "Long edge of the returned image."}}},
                           {"save_path", prop("string", "Absolute .png path for the full-size image.")},
                           {"overwrite", prop("boolean", "Replace an existing `save_path`.")},
                           {"include_image", prop("boolean", "Return the image itself (default true); false returns only the path.")}}),
            kObjects | kInstances | kParts, false),
        [](const json& args, ToolContext& ctx) {
            const int  max_dim = std::clamp(arg_int(args, "max_dim", 1280), 256, 2000);
            wxImage    full;
            ToolResult out = ToolResult::ok(render(args, ctx, full));
            if (arg_bool(args, "include_image", true)) {
                const wxSize  size   = fit_within(full.GetSize(), max_dim);
                const wxImage scaled = size == full.GetSize() ? full : full.Scale(size.x, size.y, wxIMAGE_QUALITY_HIGH);
                out.data["image_width"]  = size.x;
                out.data["image_height"] = size.y;
                out.content.push_back({{"type", "image"}, {"mimeType", "image/png"}, {"data", base64(encode_png(scaled))}});
            }
            return out;
        });
    catalog.add(with_target_ids(std::move(render_view)));
}

}}} // namespace Slic3r::GUI::Mcp
