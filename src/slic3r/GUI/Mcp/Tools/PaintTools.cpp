// Painting by rule: object_paint's acting form, which paints supports, seams, colors or fuzzy skin on an object's model
// parts from a selector (PaintSelector.hpp) with no gizmo, as FacetPaint (libslic3r/FacetPaint.hpp) does it; and
// object_paint_stats, which reads what is painted where. object_paint itself, and its gizmo form, are in
// ObjectTools.cpp, which hands a call with an acting argument to paint_from_args().

#include "slic3r/GUI/Mcp/CanvasTarget.hpp"
#include "slic3r/GUI/Mcp/McpTargets.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/PaintSelector.hpp"
#include "slic3r/GUI/Mcp/PaintStats.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Operations/GizmoOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/FacetPaint.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "admesh/stl.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
using namespace Paint;

namespace {

double r3(double v) { return std::round(v * 1e3) / 1e3 + 0.; }

ToolFailure invalid(const std::string& message, const std::string& hint = {})
{
    json details{{"code", "invalid_argument"}};
    if (!hint.empty())
        details["hint"] = hint;
    return ToolFailure(message, std::move(details));
}

// The model parts one call paints, or reads: every model part of the object, or `only_part`, seen through instance
// `inst`. A part named that is no model part is refused, as no gizmo paints one.
void add_targets(Model& model, int obj, int inst, int only_part, std::vector<PaintTarget>& out)
{
    ModelObject& object = *model.objects[std::size_t(obj)];
    if (object.instances.empty())
        throw invalid("Object " + std::to_string(obj) + " has no instance to paint through");
    for (int v = 0; v < int(object.volumes.size()); ++v) {
        if (only_part >= 0 && v != only_part)
            continue;
        ModelVolume* volume = object.volumes[std::size_t(v)];
        if (!volume->is_model_part()) {
            if (only_part < 0)
                continue;
            throw ToolFailure("Part " + std::to_string(v) + " of object " + std::to_string(obj) + " is a " +
                                  volume_type_name(volume->type()) + ", and only model parts take paint",
                              {{"code", "not_a_model_part"}});
        }
        const bool known = std::any_of(out.begin(), out.end(), [&](const PaintTarget& t) { return t.volume == volume; });
        if (!known)
            out.push_back({&object, obj, volume, v, inst, object.instances[std::size_t(inst)]->get_matrix()});
    }
}

// object_paint's targets: the object's model parts through the instance named (the first by default), or the one part
// named, through the instance given beside it.
std::vector<PaintTarget> paint_targets(Plater& plater, const json& args)
{
    Model&                      model     = plater.model();
    const Selection&            selection = plater.get_view3D_canvas3D()->get_selection();
    const Ops::Outcome<Targets> named     = resolve_targets(model, &selection, args, kObjects | kInstances | kParts, true);
    if (!named)
        throw refused(named.refusal());
    const Targets&           t = named.value();
    std::vector<PaintTarget> out;
    if (!t.parts.empty()) {
        const auto [obj, part] = t.parts.front();
        const ModelObject& object = *model.objects[std::size_t(obj)];
        int                inst   = 0;
        if (args.contains("instance")) {
            // A part wins over an instance where the targets are read, so the instance it is seen through is checked here.
            inst = arg_int(args, "instance", 0);
            if (inst < 0 || inst >= int(object.instances.size()))
                throw invalid("instance " + std::to_string(inst) + " is out of range: object " + std::to_string(obj) + " has " +
                              std::to_string(object.instances.size()) + " instances");
            check_expected_ids(object, nullptr, object.instances[std::size_t(inst)], args);
        } else if (t.from_selection && selection.get_instance_idx() >= 0)
            inst = selection.get_instance_idx();
        add_targets(model, obj, inst, part, out);
    } else if (!t.instances.empty())
        add_targets(model, t.instances.front().first, t.instances.front().second, -1, out);
    else if (!t.objects.empty())
        add_targets(model, t.objects.front(), 0, -1, out);
    if (out.empty())
        throw ToolFailure("The object has no model part to paint", {{"code", "not_a_model_part"}});
    return out;
}

// Whether the camera a pixel seed gives, as app_state.camera gives it, is the 3D view's now (`now`).
void check_same_camera(const json& given, const json& now, const std::string& path)
{
    const char* const hint = "Take the pixel from the 3D view as it is now (window_screenshot), or leave camera out.";
    bool              any  = false;
    for (const char* key : {"look_at", "position"}) {
        if (!given.contains(key))
            continue;
        any            = true;
        const json& v  = given[key];
        bool        ok = v.is_array() && v.size() == 3;
        for (std::size_t i = 0; ok && i < 3; ++i)
            ok = v[i].is_number() && std::abs(v[i].get<double>() - now[key][i].get<double>()) <= 0.01;
        if (!ok)
            throw ToolFailure("`" + path + "." + key + "` is not the 3D view's: the view moved since this camera was read",
                              {{"code", "camera_moved"}, {"camera", now}, {"hint", hint}});
    }
    if (given.contains("zoom")) {
        any                 = true;
        const json&  z      = given["zoom"];
        const double actual = now["zoom"].get<double>();
        if (!z.is_number() || std::abs(z.get<double>() - actual) > std::max(1e-3 * actual, 1e-4))
            throw ToolFailure("`" + path + ".zoom` is not the 3D view's: the view was zoomed since this camera was read",
                              {{"code", "camera_moved"}, {"camera", now}, {"hint", hint}});
    }
    if (given.contains("type")) {
        any = true;
        if (given["type"] != now["type"])
            throw ToolFailure("`" + path + ".type` is not the 3D view's projection", {{"code", "camera_moved"}, {"camera", now}, {"hint", hint}});
    }
    if (!any)
        throw invalid("`" + path + "` must be app_state.camera ({type, look_at, position, zoom}) or a screenshot's camera "
                      "({view_matrix, projection_matrix, width, height})");
}

// The ray through a pixel seed's pixel: a screenshot's camera by its matrices, else the 3D view's camera now, the pixel
// being logical pixels of the 3D view as mouse_gesture takes them.
std::pair<Vec3d, Vec3d> live_pixel_ray(Plater& plater, const Vec2d& pixel, const json& camera, const std::string& path)
{
    if (camera.is_object() && camera.contains("view_matrix"))
        return matrix_camera_ray(camera, pixel, path);
    GLCanvas3D*  canvas = plater.get_view3D_canvas3D();
    Camera&      live   = plater.get_camera();
    const double scale  = canvas->get_scale();
    if (camera.is_object())
        check_same_camera(camera, camera_state(live, scale), path);
    const std::array<int, 4>& viewport = live.get_viewport();
    const double              width = viewport[2] / scale, height = viewport[3] / scale;
    if (!(width > 0.) || !(height > 0.))
        throw ToolFailure("`" + path + "`: the 3D view has not been drawn yet", {{"code", "invalid_argument"},
                                                                                 {"hint", "Show it with view_set {tab: \"prepare\"} first."}});
    if (pixel.x() < 0. || pixel.y() < 0. || pixel.x() > width || pixel.y() > height)
        throw invalid("`" + path + "` is outside the 3D view, " + std::to_string(int(width)) + " x " + std::to_string(int(height)) +
                          " logical pixels",
                      "A pixel is [u, v]: u to the right and v down from the 3D view's top-left corner.");
    const CanvasView view{live.get_view_matrix(), live.get_projection_matrix(), viewport, scale};
    return pixel_ray(view, pixel);
}

// What a gizmo of the type names its own edits in the undo history.
std::string snapshot_name(FacetPaint::Channel channel)
{
    switch (channel) {
    case FacetPaint::Channel::Seam: return _u8L("Paint-on seam editing");
    case FacetPaint::Channel::Color: return _u8L("Color painting editing");
    case FacetPaint::Channel::FuzzySkin: return _u8L("Paint-on fuzzy skin editing");
    default: return _u8L("Paint-on supports editing");
    }
}

// What the painting gizmos do after a stroke (GLGizmoFdmSupports::update_model_object() and its siblings): the object
// list's info rows, the plate's filaments for color, the background process; and a frame, so the 3D view shows new
// color paint, which it reads by its timestamp.
void after_paint(Plater& plater, const std::set<int>& objects, FacetPaint::Channel channel)
{
    for (int obj : objects) {
        wxGetApp().obj_list()->update_info_items(std::size_t(obj));
        if (channel == FacetPaint::Channel::Color)
            plater.get_partplate_list().notify_instance_update(obj, 0);
    }
    plater.schedule_background_process();
    GLCanvas3D* canvas = plater.get_view3D_canvas3D();
    canvas->set_as_dirty();
    canvas->request_extra_frame();
}

// What makes paint of `state` have no effect on the targets, as the settings stand.
void setting_warnings(const std::vector<PaintTarget>& targets, FacetPaint::Channel channel, EnforcerBlockerType state, json& warnings)
{
    const DynamicPrintConfig& process = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    std::set<std::string>     said;
    const auto                value = [&process](const char* key, const PaintTarget& t) {
        const json effective = effective_setting(key, process, *t.object, t.volume)["effective"];
        return effective.is_string() ? effective.get<std::string>() : std::string();
    };
    for (const PaintTarget& t : targets) {
        const std::string object = "object " + std::to_string(t.obj_idx);
        if (channel == FacetPaint::Channel::Support && state == EnforcerBlockerType::ENFORCER) {
            if (value("enable_support", t) == "0" && said.insert("enable_support").second)
                warnings.push_back("Supports are off for " + object + " (enable_support): enforcers take effect only with it on");
            const std::string type = value("support_type", t);
            if (type.find("auto") != std::string::npos && said.insert("support_type").second)
                warnings.push_back("support_type of " + object + " is " + type +
                                   ": enforcers add to the automatic supports; normal(manual) or tree(manual) supports only "
                                   "what is enforced");
        }
        if (channel == FacetPaint::Channel::FuzzySkin && state == EnforcerBlockerType::FUZZY_SKIN &&
            value("fuzzy_skin", t) == "disabled_fuzzy" && said.insert("fuzzy_skin").second)
            warnings.push_back("fuzzy_skin of " + object + " is disabled_fuzzy, which ignores painted fuzzy skin; set it to none "
                               "(painted only) or another mode");
    }
}

std::map<std::string, double> areas(FacetPaint::Channel channel, const FacetPaint::Stats& stats)
{
    std::map<std::string, double> out;
    for (const FacetPaint::StateStats& s : stats.states)
        out[state_name(channel, s.state)] += s.area;
    return out;
}

json areas_json(const std::map<std::string, double>& areas)
{
    json out = json::object();
    for (const auto& [state, area] : areas)
        out[state] = r3(area);
    return out;
}

// Where a part is, as the replies name it.
json part_header(const PaintTarget& t)
{
    const ModelInstance& instance = *t.object->instances[std::size_t(t.inst_idx)];
    return {{"object", t.obj_idx},           {"object_id", t.object->id().id}, {"part", t.vol_idx},
            {"part_id", t.volume->id().id},  {"name", t.volume->name},         {"instance", t.inst_idx},
            {"instance_id", instance.id().id}};
}

// "several instances share the object's paint" for each object of the targets that has more than one.
void instance_warnings(const std::vector<PaintTarget>& targets, json& warnings)
{
    std::set<int> said;
    for (const PaintTarget& t : targets)
        if (t.object->instances.size() > 1 && said.insert(t.obj_idx).second)
            warnings.push_back("Object " + std::to_string(t.obj_idx) + " has " + std::to_string(t.object->instances.size()) +
                               " instances, which share its paint; positions in the world frame are read through instance " +
                               std::to_string(t.inst_idx));
}

const char* const kSelectorGrammar =
    "What to paint: an object of one key. `{all: true}`; facets `[ids]` or `{ids, part}`; normal `{direction, max_angle_deg}`; "
    "overhang `{threshold_deg, up}`, the facets facing down within `threshold_deg` of the horizontal, as "
    "`support_threshold_angle`; `z_range` `{min, max}`; slab `{normal, min, max}`; halfspace `{point, normal}`; box `{min, max}` "
    "or `{center, size, rotation_deg}`; sphere `{center, radius}`; cylinder `{base, axis, radius, height}`; capsule "
    "`{a, b, radius}`; stroke `{path, radius, connected_only}`, a brush along points or seeds; connected `{seed, angle_deg}`, "
    "smart fill from a seed up to edges sharper than `angle_deg` (default 30); `same_state` `{seed, angle_deg}`, bucket fill, "
    "the whole selector or an operand of a top-level and; and `[...]`, or `[...]`, not `{...}`. Points are mm in the 3D "
    "view, as `object_list` gives boxes, or with frame \"object\" in the object's own coordinates. A seed is `{point}` "
    "(snapped to the surface), `{ray: {origin, direction}}`, `{facet, part}` or `{pixel: [u, v]}`, logical pixels of the 3D "
    "view as `mouse_gesture` takes them; with camera, `app_state.camera` (refused once the view moved) or a screenshot's "
    "`{view_matrix, projection_matrix, width, height}`.";

const char* const kStatePattern = "^(enforce|block|fuzzy|none|filament_[0-9]+)$";

} // namespace

const std::vector<std::string>& paint_acting_args()
{
    static const std::vector<std::string> names{"selector", "action", "state", "only_where", "mode", "resolution_mm",
                                                "max_new_triangles", "dry_run"};
    return names;
}

std::vector<Property> paint_rule_props()
{
    json state      = prop("string", "The state painted: supports and seam enforce or block, `fuzzy_skin` fuzzy, color "
                                     "`filament_<n>` (a slot of `filament_list`), or none. Needed by set and replace.");
    json only_where = prop("string", "Repaint only the surface in this state now, a state as state names it.");
    state["pattern"] = only_where["pattern"] = kStatePattern;
    json selector                            = {{"type", "object"}, {"description", kSelectorGrammar}};
    return {
        {"selector", std::move(selector)},
        {"action", enum_prop({"set", "erase", "replace", "clear"},
                             "set (default) paints state inside the selector; erase removes paint there; replace clears the "
                             "type's paint on the parts, then paints; clear removes it all and takes no selector.")},
        {"state", std::move(state)},
        {"only_where", std::move(only_where)},
        {"mode", enum_prop({"precise", "facets"}, "precise (default) cuts the boundary through facets, down to `resolution_mm`; "
                                                  "facets paints whole facets, those whose centroid it selects.")},
        {"resolution_mm", {{"type", "number"}, {"minimum", 0.05}, {"maximum", 50}, {"default", 0.3},
                           {"description", "The longest edge of a triangle on a painted boundary, mm."}}},
        {"max_new_triangles", {{"type", "integer"}, {"minimum", 1000}, {"maximum", 5000000}, {"default", 300000},
                               {"description", "The triangles a call may add; past it the resolution is coarsened until it fits."}}},
        {"dry_run", prop("boolean", "Report what would change, and change nothing.")},
    };
}

std::string paint_rule_description()
{
    std::string names;
    for (const std::string& name : paint_acting_args())
        names += (names.empty() ? "`" : ", `") + name + "`";
    return " Acts from arguments: " + names +
           ". With none of them it opens the gizmo. With them it paints by rule with no gizmo, as the gizmo's tools would: "
           "every model part of the object, or the part given (a gizmo opens on no part), points in the 3D view being read "
           "through the instance named, the first by default. Paint is the object's, which all its instances show. One undo "
           "step. Reply: changed (with `dry_run`, `would_change`), the area painted per state before and after (mm2), and per "
           "part `facets_selected`, `triangles_added`, `resolution_used_mm` and the areas, where each seed landed, and warnings "
           "(the settings that leave the paint unused, a selector that touched nothing). `object_paint_stats` reads paint.";
}

json paint_from_args(const json& args)
{
    Plater&                        plater  = ui_plater();
    const FacetPaint::Channel      channel = channel_of(arg_string(args, "type"));
    const std::string              action  = arg_string(args, "action", "set");
    const int                      slots   = wxGetApp().filaments_cnt();
    const int                      any     = int(EnforcerBlockerType::ExtruderMax);
    const std::vector<PaintTarget> targets = paint_targets(plater, args);

    EnforcerBlockerType state = EnforcerBlockerType::NONE;
    if (action == "set" || action == "replace") {
        if (!args.contains("state"))
            throw invalid("action " + action + " needs state, what it paints",
                          channel == FacetPaint::Channel::Color     ? "color takes filament_<n> or none." :
                          channel == FacetPaint::Channel::FuzzySkin ? "fuzzy_skin takes fuzzy or none." :
                                                                      "supports and seam take enforce, block or none.");
        state = parse_state(channel, args["state"], "state", slots);
    } else if (args.contains("state") && parse_state(channel, args["state"], "state", any) != EnforcerBlockerType::NONE)
        throw invalid("action " + action + " removes paint, so it takes no state but none",
                      action == "erase" ? "Paint a state with action set." : "Clear and paint with action replace.");
    if (action == "clear" && args.contains("selector"))
        throw invalid("action clear removes all the type's paint and takes no selector",
                      "Remove paint inside a region with action erase and a selector.");
    if (action != "clear" && !args.contains("selector"))
        throw invalid("action " + action + " needs a selector", "{all: true} selects the whole surface.");
    std::optional<EnforcerBlockerType> only_where;
    if (args.contains("only_where"))
        only_where = parse_state(channel, args["only_where"], "only_where", any);

    const std::string mode       = arg_string(args, "mode", "precise");
    const double      resolution = arg_double(args, "resolution_mm", 0.3);
    const int         max_new    = arg_int(args, "max_new_triangles", 300000);
    const bool        dry_run    = arg_bool(args, "dry_run", false);
    if (!(resolution >= 0.05 && resolution <= 50.))
        throw invalid("resolution_mm must be from 0.05 to 50");
    if (max_new < 1000 || max_new > 5000000)
        throw invalid("max_new_triangles must be from 1000 to 5000000");

    SelectorSpec spec;
    if (action != "clear") {
        spec = parse_selector(args["selector"]);
        resolve_seeds(spec, targets, [&plater](const Vec2d& pixel, const json& camera, const std::string& path) {
            return live_pixel_ray(plater, pixel, camera, path);
        });
    }

    // Everything is worked out before anything changes, so a refusal leaves the paint as it was.
    std::vector<FacetPaint::Result> results;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const PaintTarget&  t = targets[i];
        FacetPaint::Request request;
        request.selector          = action == "clear" ? FacetPaint::Selector::none() : compile(spec, targets, i);
        request.state             = state;
        request.only_where        = only_where;
        request.clear_first       = action == "replace" || action == "clear";
        request.mode              = mode == "facets" ? FacetPaint::Mode::WholeFacets : FacetPaint::Mode::Precise;
        request.resolution        = resolution;
        request.max_new_triangles = std::size_t(max_new);
        request.coarsen_to_fit    = true;
        request.max_state         = FacetPaint::max_state(channel);
        try {
            results.push_back(FacetPaint::apply(t.volume->mesh(), FacetPaint::annotation(*t.volume, channel).get_data(), t.transforms(), request));
        } catch (const Slic3r::InvalidArgument& e) {
            throw invalid(std::string("`selector`: ") + e.what() + " (part " + std::to_string(t.vol_idx) + ")");
        }
        if (results.back().status == FacetPaint::Status::TooFine)
            throw ToolFailure("Painting part " + std::to_string(t.vol_idx) + " would add more than " + std::to_string(max_new) +
                                  " triangles even at a coarser resolution",
                              {{"code", "too_fine"},
                               {"part", t.vol_idx},
                               {"hint", "Use mode facets, a smaller region or a larger max_new_triangles."}});
    }
    const bool changed = std::any_of(results.begin(), results.end(), [](const FacetPaint::Result& r) { return r.changed; });

    if (changed && !dry_run) {
        // An open painting gizmo writes its own paint as it closes, and would read the model's again only when reopened.
        Ops::close_open_gizmo();
        Plater::TakeSnapshot snapshot(&plater, snapshot_name(channel));
        std::set<int>        objects;
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (!results[i].changed)
                continue;
            TriangleSelector::TriangleSplittingData data = results[i].data;
            FacetPaint::annotation(*targets[i].volume, channel).set_data(std::move(data));
            objects.insert(targets[i].obj_idx);
        }
        after_paint(plater, objects, channel);
    }

    json                          parts = json::array();
    std::size_t                   added = 0, selected = 0;
    double                        used  = resolution;
    std::map<std::string, double> before_total, after_total;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const FacetPaint::Result&           r      = results[i];
        const std::map<std::string, double> before = areas(channel, r.before), after = areas(channel, r.after);
        json                                delta  = json::object();
        for (const auto& [name, area] : after)
            delta[name] = r3(area - (before.count(name) ? before.at(name) : 0.));
        for (const auto& [name, area] : before)
            if (!after.count(name))
                delta[name] = r3(-area);
        for (const auto& [name, area] : before)
            before_total[name] += area;
        for (const auto& [name, area] : after)
            after_total[name] += area;
        json entry                  = part_header(targets[i]);
        entry["changed"]            = r.changed && !dry_run;
        entry["facets_selected"]    = r.facets_selected;
        entry["triangles_added"]    = r.triangles_added;
        entry["resolution_used_mm"] = r3(r.resolution_used);
        entry["surface_mm2"]        = r3(r.after.total_area);
        entry["before"]             = states_json(channel, r.before);
        entry["after"]              = states_json(channel, r.after);
        entry["delta_mm2"]          = std::move(delta);
        parts.push_back(std::move(entry));
        added += r.triangles_added;
        selected += r.facets_selected;
        used = std::max(used, r.resolution_used);
    }

    json out{{"changed", changed && !dry_run},
             {"type", channel_type(channel)},
             {"action", action},
             {"mode", mode},
             {"resolution_mm", resolution},
             {"resolution_used_mm", r3(used)},
             {"coarsened", used > resolution + 1e-9},
             {"facets_selected", selected},
             {"triangles_added", added},
             {"area_mm2", {{"before", areas_json(before_total)}, {"after", areas_json(after_total)}}},
             {"parts", std::move(parts)}};
    if (dry_run) {
        out["dry_run"]      = true;
        out["would_change"] = changed;
    }
    if (action == "set" || action == "replace")
        out["state"] = state_name(channel, state);
    if (action != "clear" && has_seeds(spec))
        out["seeds"] = seeds_json(spec, targets);

    json warnings = json::array();
    if (used > resolution + 1e-9)
        warnings.push_back("The resolution was coarsened to " + std::to_string(r3(used)) + " mm to stay within " +
                           std::to_string(max_new) + " new triangles (max_new_triangles)");
    if (action != "clear" && selected == 0)
        warnings.push_back("The selector touched no facet of the parts: check its points against object_paint_stats' boxes, "
                           "and its frame (world unless frame is object)");
    else if (!changed)
        warnings.push_back("Nothing changed: what the selector touched is in that state already");
    if (changed && (action == "set" || action == "replace"))
        setting_warnings(targets, channel, state, warnings);
    instance_warnings(targets, warnings);
    if (!warnings.empty())
        out["warnings"] = std::move(warnings);
    return out;
}

namespace {

// object_paint_stats: what is painted on the model parts of the targets.
json paint_stats(const json& args)
{
    Plater&                     plater = ui_plater();
    Model&                      model  = plater.model();
    const Ops::Outcome<Targets> named  = resolve_targets(model, &plater.get_view3D_canvas3D()->get_selection(), args,
                                                         kObjects | kInstances | kParts, false);
    if (!named)
        throw refused(named.refusal());
    std::vector<PaintTarget> targets;
    for (int obj : named.value().objects)
        add_targets(model, obj, 0, -1, targets);
    for (const auto& [obj, inst] : named.value().instances)
        add_targets(model, obj, inst, -1, targets);
    for (const auto& [obj, part] : named.value().parts)
        add_targets(model, obj, 0, part, targets);

    std::vector<FacetPaint::Channel> channels;
    if (args.contains("type"))
        channels.push_back(channel_of(arg_string(args, "type")));
    else
        channels = {FacetPaint::Channel::Support, FacetPaint::Channel::Seam, FacetPaint::Channel::Color, FacetPaint::Channel::FuzzySkin};
    const bool        regions = arg_bool(args, "regions", false);
    const bool        facets  = arg_bool(args, "facets", false);
    const std::size_t limit   = std::size_t(std::max(1, arg_int(args, "limit", 20)));

    json parts = json::array();
    for (const PaintTarget& t : targets) {
        json                        entry = part_header(t);
        const indexed_triangle_set& its   = t.volume->mesh().its;
        const Transform3d           world = t.world_from_mesh(), object = t.volume->get_matrix();
        BoundingBoxf3               box, box_object;
        for (const stl_vertex& v : its.vertices) {
            box.merge(Vec3d(world * v.cast<double>()));
            box_object.merge(Vec3d(object * v.cast<double>()));
        }
        entry["facets"]     = its.indices.size();
        entry["box"]        = box_json(box);
        entry["box_object"] = box_json(box_object);
        json   painted      = json::object();
        double surface      = -1.;
        for (FacetPaint::Channel channel : channels) {
            const FacetsAnnotation& annotation = FacetPaint::annotation(*t.volume, channel);
            if (annotation.empty() && channels.size() > 1)
                continue;
            const FacetPaint::Stats stats = FacetPaint::statistics(t.volume->mesh(), annotation.get_data(), t.transforms(),
                                                                   FacetPaint::max_state(channel));
            surface                       = stats.total_area;
            json reading{{"states", states_json(channel, stats)}, {"triangles", stats.live_triangles}};
            if (regions) {
                std::size_t total     = 0;
                reading["regions"]       = regions_json(t, channel, limit, total);
                reading["regions_total"] = total;
            }
            if (facets)
                reading["facet_ids"] = facets_json(t, channel, std::max<std::size_t>(limit, 200));
            painted[channel_type(channel)] = std::move(reading);
        }
        if (surface < 0.)
            surface = FacetPaint::statistics(t.volume->mesh(), TriangleSelector::TriangleSplittingData{}, t.transforms()).total_area;
        entry["surface_mm2"] = r3(surface);
        entry["channels"]    = std::move(painted);
        parts.push_back(std::move(entry));
    }
    json out{{"parts", std::move(parts)}};
    json warnings = json::array();
    instance_warnings(targets, warnings);
    if (!warnings.empty())
        out["warnings"] = std::move(warnings);
    return out;
}

} // namespace

void register_paint_tools(CommandCatalog& catalog)
{
    NativeCommand stats = with_target_ids(inspect_tool(
        "object_paint_stats", L("Paint statistics"),
        "What is painted where on model parts: the objects', instances' or parts' named, else the selection's. Per part: "
        "object, part, instance and their ids, name, facets, box (mm in the 3D view, through the instance, the first of an "
        "object), `box_object` (the object's own coordinates), `surface_mm2`, and channels, by type (supports, seam, color, "
        "`fuzzy_skin`), each with its states (enforce, block, fuzzy, `filament_<n>`), their area in mm2, fraction of the "
        "surface, triangles and boxes. Without type it lists only the types painted. regions adds the connected painted "
        "regions, largest first (state, area, box, centroid, `mean_normal`, flatness), so a patch under an overhang tells from "
        "a stray one; facets adds the facet ids painted in each state. These are the coordinates `object_paint` selectors take.",
        with_targets(object_schema({{"type", enum_prop({"supports", "seam", "color", "fuzzy_skin"}, "Read this type only, painted or not.")},
                                    {"regions", prop("boolean", "Add the connected painted regions. Default false.")},
                                    {"facets", prop("boolean", "Add the ids of the facets painted. Default false.")},
                                    {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}, {"default", 20},
                                               {"description", "Regions per type and part; facet ids per state, at least 200."}}}}),
                     kObjects | kInstances | kParts, false),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(ctx.run_ui([&] { return paint_stats(args); })); }));
    stats.examples = json::parse(R"json([
        {"title": "Where object 0 has support paint", "calls": [
            {"tool": "object_paint_stats", "args": {"objects": [0], "type": "supports", "regions": true}}]}])json");
    catalog.add(std::move(stats));
}

}}} // namespace Slic3r::GUI::Mcp
