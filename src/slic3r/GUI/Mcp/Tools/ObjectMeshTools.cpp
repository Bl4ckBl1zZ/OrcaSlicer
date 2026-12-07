// The object commands that read or convert an object's mesh as a whole, registered with the other object commands
// (register_object_tools()): object_mesh_describe measures meshes without changing them (stats, overhangs, the flat
// faces an object can be laid on, what a ray or a pixel of the 3D view hits, the distance between two points), and
// object_convert_units scales objects modelled in inches or meters to millimeters, or back, as the object menu's
// Convert from Inches / Meters items do. The geometry is MeshGeometry.hpp's.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/CanvasTarget.hpp"
#include "slic3r/GUI/Mcp/McpTargets.hpp"
#include "slic3r/GUI/Mcp/MeshGeometry.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/Operations/PlateOps.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr unsigned kEveryTarget = kObjects | kInstances | kParts;

json vec3(const Vec3d& v) { return {rounded(v.x(), 1e4) + 0., rounded(v.y(), 1e4) + 0., rounded(v.z(), 1e4) + 0.}; }

json box_json(const BoundingBoxf3& box)
{
    if (!box.defined)
        return nullptr;
    return {{"min", vec3(box.min)}, {"max", vec3(box.max)}, {"size", vec3(box.size())}};
}

Vec3d to_vec3(const json& v, const char* what)
{
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw ToolFailure(std::string(what) + " must be [x, y, z], three numbers", {{"code", "invalid_argument"}});
    return {v[0].get<double>(), v[1].get<double>(), v[2].get<double>()};
}

// A mesh as it stands on the bed: the volume's mesh, shared with the model so nothing is copied, and where it is.
struct PlacedMesh
{
    std::shared_ptr<const TriangleMesh> mesh;
    Transform3d                         world = Transform3d::Identity();
    int                                 part  = 0;
};

// What a target of object_mesh_describe measures: one instance of an object, its model parts or the one part named, read
// on the UI thread and measured after it.
struct Subject
{
    json                    name; // {object, object_id, instance, instance_id} and {part, part_id} for a part
    std::vector<PlacedMesh> meshes;
    TriangleMesh            unplaced; // its model parts turned as the instance turns them, not moved: for flat faces
    double                  bed_z = 0.; // the lowest point of the instance, which rests there
};

json instance_name(const ModelObject& object, int o, int i)
{
    return {{"object", o}, {"object_id", object.id().id}, {"instance", i}, {"instance_id", object.instances[std::size_t(i)]->id().id}};
}

// The targets as subjects: an object is its first instance, an instance itself, a part the part on the first instance.
// UI thread.
std::vector<Subject> subjects_of(const Model& model, const Targets& targets, bool with_unplaced)
{
    std::vector<std::pair<int, int>> instances = targets.instances;
    for (int o : targets.objects)
        instances.emplace_back(o, 0);
    std::vector<Subject> out;
    const auto add = [&](int o, int i, int only_part) {
        const ModelObject& object = *model.objects[std::size_t(o)];
        if (object.instances.empty())
            throw ToolFailure("object " + std::to_string(o) + " has no instance");
        const ModelInstance& instance = *object.instances[std::size_t(i)];
        Subject              subject;
        subject.name  = instance_name(object, o, i);
        subject.bed_z = object.instance_bounding_box(std::size_t(i)).min.z();
        for (std::size_t p = 0; p < object.volumes.size(); ++p) {
            const ModelVolume& volume = *object.volumes[p];
            if (only_part >= 0 ? int(p) != only_part : !volume.is_model_part())
                continue;
            subject.meshes.push_back({volume.get_mesh_shared_ptr(), instance.get_matrix() * volume.get_matrix(), int(p)});
            if (with_unplaced) {
                TriangleMesh mesh = volume.mesh();
                mesh.transform(instance.get_matrix_no_offset() * volume.get_matrix());
                subject.unplaced.merge(mesh);
            }
        }
        if (only_part >= 0) {
            subject.name["part"]    = only_part;
            subject.name["part_id"] = object.volumes[std::size_t(only_part)]->id().id;
        }
        out.push_back(std::move(subject));
    };
    for (const auto& [o, i] : instances)
        add(o, i, -1);
    for (const auto& [o, p] : targets.parts)
        add(o, 0, p);
    return out;
}

json stats_of(const Subject& subject)
{
    std::size_t   facets = 0;
    double        volume = 0., area = 0.;
    int           open_edges = 0, shells = 0;
    BoundingBoxf3 box;
    for (const PlacedMesh& placed : subject.meshes) {
        const TriangleMeshStats& stats = placed.mesh->stats();
        facets += placed.mesh->facets_count();
        volume += double(stats.volume) * std::abs(placed.world.linear().determinant());
        area += MeshGeometry::surface_area(placed.mesh->its, placed.world);
        open_edges += stats.open_edges;
        shells += stats.number_of_parts;
        box.merge(placed.mesh->transformed_bounding_box(placed.world));
    }
    json out = subject.name;
    out.update({{"facets", facets},
                {"volume_mm3", rounded(volume, 1e3)},
                {"area_mm2", rounded(area, 1e3)},
                {"manifold", open_edges == 0},
                {"open_edges", open_edges},
                {"shells", shells},
                {"bbox", box_json(box)}});
    return out;
}

json overhangs_of(const Subject& subject, double threshold, std::size_t limit)
{
    double                                                   area = 0., surface = 0., lowest = 0.;
    std::size_t                                              facets = 0;
    bool                                                     any    = false;
    std::vector<std::pair<MeshGeometry::OverhangCluster, int>> clusters;
    for (const PlacedMesh& placed : subject.meshes) {
        const MeshGeometry::OverhangReport report = MeshGeometry::overhangs(placed.mesh->its, placed.world, threshold, subject.bed_z);
        surface += MeshGeometry::surface_area(placed.mesh->its, placed.world);
        area += report.area;
        facets += report.facets;
        if (report.facets > 0) {
            lowest = any ? std::min(lowest, report.lowest_z) : report.lowest_z;
            any    = true;
        }
        for (const MeshGeometry::OverhangCluster& cluster : report.clusters)
            clusters.emplace_back(cluster, placed.part);
    }
    std::sort(clusters.begin(), clusters.end(), [](const auto& a, const auto& b) { return a.first.area > b.first.area; });
    json listed = json::array();
    for (std::size_t k = 0; k < clusters.size() && k < limit; ++k)
        listed.push_back({{"part", clusters[k].second},
                          {"area_mm2", rounded(clusters[k].first.area, 1e3)},
                          {"facets", clusters[k].first.facets},
                          {"box", box_json(clusters[k].first.box)}});
    json out = subject.name;
    out.update({{"threshold_deg", threshold},
                {"area_mm2", rounded(area, 1e3)},
                {"facets", facets},
                {"share_of_surface", surface > 0. ? rounded(area / surface, 1e4) : 0.},
                {"lowest_z", any ? json(rounded(lowest, 1e4)) : json()},
                {"cluster_count", clusters.size()},
                {"clusters", std::move(listed)}});
    return out;
}

json flat_faces_of(const Subject& subject)
{
    json faces = json::array();
    const std::vector<MeshGeometry::FlatFace> found = MeshGeometry::flat_faces(subject.unplaced);
    for (std::size_t k = 0; k < found.size(); ++k) {
        json face{{"rank", k}, {"normal", vec3(found[k].normal)}, {"area_mm2", rounded(found[k].area, 1e3)}};
        // Already the face it stands on.
        if (found[k].normal.z() < -0.9998)
            face["on_bed"] = true;
        faces.push_back(std::move(face));
    }
    json out     = subject.name;
    out["faces"] = std::move(faces);
    return out;
}

// What object_mesh_describe {kind: "raycast"} casts the ray at: the targets, every instance of an object named, else every
// instance of every object; their model parts, or a part named. UI thread.
std::vector<std::pair<json, PlacedMesh>> ray_candidates(const Model& model, const std::optional<Targets>& targets)
{
    std::vector<std::pair<json, PlacedMesh>> out;
    const auto add = [&](int o, int i, int only_part) {
        const ModelObject& object = *model.objects[std::size_t(o)];
        for (std::size_t p = 0; p < object.volumes.size(); ++p) {
            const ModelVolume& volume = *object.volumes[p];
            if (only_part >= 0 ? int(p) != only_part : !volume.is_model_part())
                continue;
            json name       = instance_name(object, o, i);
            name["part"]    = p;
            name["part_id"] = volume.id().id;
            out.emplace_back(std::move(name),
                             PlacedMesh{volume.get_mesh_shared_ptr(), object.instances[std::size_t(i)]->get_matrix() * volume.get_matrix(), int(p)});
        }
    };
    const auto every_instance = [&](int o, int only_part) {
        for (std::size_t i = 0; i < model.objects[std::size_t(o)]->instances.size(); ++i)
            add(o, int(i), only_part);
    };
    if (!targets) {
        for (std::size_t o = 0; o < model.objects.size(); ++o)
            every_instance(int(o), -1);
        return out;
    }
    for (int o : targets->objects)
        every_instance(o, -1);
    for (const auto& [o, i] : targets->instances)
        add(o, i, -1);
    for (const auto& [o, p] : targets->parts)
        every_instance(o, p);
    return out;
}

json describe(const json& args, ToolContext& ctx)
{
    const std::string kind = arg_string(args, "kind", "stats");
    if (kind == "distance") {
        if (!args.contains("a") || !args.contains("b"))
            throw ToolFailure("A distance needs the points a and b", {{"code", "invalid_argument"}});
        if (names_targets(args))
            throw ToolFailure("A distance is between two points; leave the targets out", {{"code", "invalid_argument"}});
        const Vec3d delta = to_vec3(args["b"], "b") - to_vec3(args["a"], "a");
        return {{"distance", rounded(delta.norm(), 1e4)}, {"delta", vec3(delta)}, {"horizontal", rounded(std::hypot(delta.x(), delta.y()), 1e4)}};
    }
    if (kind == "raycast") {
        const bool pixel = args.contains("pixel");
        if (pixel == (args.contains("origin") || args.contains("direction")))
            throw ToolFailure("A raycast needs pixel, or origin with direction", {{"code", "invalid_argument"}});
        std::pair<Vec3d, Vec3d> ray;
        if (!pixel) {
            if (!args.contains("origin") || !args.contains("direction"))
                throw ToolFailure("origin and direction go together", {{"code", "invalid_argument"}});
            ray = {to_vec3(args["origin"], "origin"), to_vec3(args["direction"], "direction")};
            if (ray.second.norm() < 1e-9)
                throw ToolFailure("direction is zero: give the way the ray goes", {{"code", "invalid_argument"}});
            ray.second.normalize();
        } else {
            const json& p = args["pixel"];
            if (!p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number())
                throw ToolFailure("pixel must be [x, y], two numbers", {{"code", "invalid_argument"}});
        }
        std::vector<std::pair<json, PlacedMesh>> candidates;
        ctx.run_ui([&] {
            Plater& plater = ui_plater();
            if (pixel) {
                // The camera the shown 3D view was last drawn with, the one app_state.camera reports and view_set moves.
                GLCanvas3D* canvas = plater.get_current_canvas3D();
                if (canvas == nullptr || canvas == plater.get_preview_canvas3D())
                    throw ToolFailure("pixel needs the Prepare view or the assemble view shown (view_set)");
                const Camera&      camera = plater.get_camera();
                const CanvasView   view{camera.get_view_matrix(), camera.get_projection_matrix(), camera.get_viewport(), canvas->get_scale()};
                const json&        p = args["pixel"];
                ray                  = pixel_ray(view, Vec2d(p[0].get<double>(), p[1].get<double>()));
            }
            std::optional<Targets> targets;
            if (names_targets(args)) {
                const Ops::Outcome<Targets> found = resolve_targets(plater.model(), nullptr, args, kEveryTarget, false);
                if (!found)
                    throw refused(found.refusal());
                targets = found.value();
            }
            candidates = ray_candidates(plater.model(), targets);
            return json();
        });
        const std::pair<json, PlacedMesh>* best = nullptr;
        MeshGeometry::RayHit                hit;
        for (const auto& candidate : candidates) {
            const MeshGeometry::RayHit h = MeshGeometry::ray_mesh(candidate.second.mesh->its, candidate.second.world, ray.first, ray.second);
            if (h.hit && (best == nullptr || h.distance < hit.distance)) {
                hit  = h;
                best = &candidate;
            }
        }
        json out{{"ray", {{"origin", vec3(ray.first)}, {"direction", vec3(ray.second)}}}};
        if (best == nullptr) {
            out["hit"] = nullptr;
            return out;
        }
        json at = best->first;
        // The point in the part's own coordinates, which stay with it when the object moves.
        at.update({{"facet", hit.facet},
                   {"point", vec3(hit.point)},
                   {"point_in_part", vec3(best->second.world.inverse() * hit.point)},
                   {"normal", vec3(hit.normal)},
                   {"distance", rounded(hit.distance, 1e4)}});
        out["hit"] = std::move(at);
        return out;
    }
    if (kind != "stats" && kind != "overhangs" && kind != "flat_faces")
        throw ToolFailure("kind is stats, overhangs, flat_faces, raycast or distance", {{"code", "invalid_argument"}});

    const double      threshold = arg_double(args, "threshold_deg", 45.);
    const std::size_t limit     = std::size_t(std::max(1, arg_int(args, "limit", 10)));
    std::vector<Subject> subjects;
    ctx.run_ui([&] {
        Plater&                     plater = ui_plater();
        const Ops::Outcome<Targets> found =
            resolve_targets(plater.model(), names_targets(args) ? nullptr : &plater.get_view3D_canvas3D()->get_selection(), args,
                            kEveryTarget, false);
        if (!found)
            throw refused(found.refusal());
        subjects = subjects_of(plater.model(), found.value(), kind == "flat_faces");
        return json();
    });
    json list = json::array();
    for (const Subject& subject : subjects)
        list.push_back(kind == "stats" ? stats_of(subject) : kind == "overhangs" ? overhangs_of(subject, threshold, limit) : flat_faces_of(subject));
    return {{kind, std::move(list)}};
}

// The conversions the object menu offers, by object_convert_units' names.
const std::vector<std::pair<std::string, ConversionType>> kConversions{{"from_inch", ConversionType::CONV_FROM_INCH},
                                                                       {"to_inch", ConversionType::CONV_TO_INCH},
                                                                       {"from_meter", ConversionType::CONV_FROM_METER},
                                                                       {"to_meter", ConversionType::CONV_TO_METER}};

// Whether `volume` already is as `type` leaves it, which the menu reads to leave its item out: converted from inches for
// from_inch, not converted for to_inch, and the same for meters.
bool converted_already(const ModelVolume& volume, ConversionType type)
{
    switch (type) {
    case ConversionType::CONV_FROM_INCH: return volume.source.is_converted_from_inches;
    case ConversionType::CONV_TO_INCH: return !volume.source.is_converted_from_inches;
    case ConversionType::CONV_FROM_METER: return volume.source.is_converted_from_meters;
    case ConversionType::CONV_TO_METER: return !volume.source.is_converted_from_meters;
    }
    return true;
}

json convert_units(const json& args)
{
    const std::string name = arg_string(args, "conversion");
    const auto        conversion =
        std::find_if(kConversions.begin(), kConversions.end(), [&name](const auto& entry) { return entry.first == name; });
    if (conversion == kConversions.end())
        throw ToolFailure("conversion is from_inch, to_inch, from_meter or to_meter", {{"code", "invalid_argument"}});
    Plater&     plater = ui_plater();
    GLCanvas3D& canvas = Ops::shown_prepare_canvas();
    if (const auto type = canvas.get_gizmos_manager().get_current_type(); type != GLGizmosManager::Undefined)
        throw ToolFailure("Close the " + gizmo_name(type) + " gizmo first (object_select {none: true})");
    const Ops::Outcome<Targets> found = resolve_targets(plater.model(), names_targets(args) ? nullptr : &canvas.get_selection(), args,
                                                        kObjects | kObjectOfSelection, false);
    if (!found)
        throw refused(found.refusal());
    std::vector<int> objects = found.value().objects;
    std::sort(objects.begin(), objects.end());
    for (int o : objects)
        for (const ModelVolume* volume : plater.model().objects[std::size_t(o)]->volumes)
            if (converted_already(*volume, conversion->second))
                throw ToolFailure("object " + std::to_string(o) + " is not offered " + name +
                                  ": the object menu offers each conversion only for objects it has not made yet, and its "
                                  "restore only for objects it converted",
                                  {{"code", "not_offered"}});
    Targets named;
    named.objects = objects;
    json converted = targets_reply(plater.model(), named);

    // The menu item converts the objects the object list selects; it takes them out of the project and adds what it
    // made at the end, in the same order.
    Ops::select_targets(named);
    plater.convert_unit(conversion->second);

    const ModelObjectPtrs& model_objects = plater.model().objects;
    Targets                made;
    for (std::size_t k = 0; k < objects.size(); ++k)
        made.objects.push_back(int(model_objects.size() - objects.size() + k));
    json reply = targets_reply(plater.model(), made);
    json sizes = json::array();
    for (int o : made.objects)
        sizes.push_back({{"object", o}, {"size", vec3(model_objects[std::size_t(o)]->instance_bounding_box(std::size_t(0)).size())}});
    reply["converted"]  = std::move(converted);
    reply["conversion"] = name;
    reply["sizes"]      = std::move(sizes);
    return reply;
}

} // namespace

void register_object_mesh_tools(CommandCatalog& catalog)
{
    NativeCommand describe_command = with_target_ids(inspect_tool(
        "object_mesh_describe", L("Measure meshes"),
        "Measure objects' meshes without changing them. kind `stats`: each target's facets, `volume_mm3`, `area_mm2`, "
        "manifold, `open_edges`, shells and bbox. `overhangs`: the area facing down within `threshold_deg` of straight down "
        "(the support painting gizmo's angle test; facets resting on the bed are left out), its share of the surface, the "
        "lowest overhanging point and the largest connected regions (clusters, up to limit, each with its part and box), to "
        "judge where supports go before slicing. `flat_faces`: the faces an object can be laid on, the planes of its convex "
        "hull as the instance turns it, largest first, each with its rank, normal and area (`on_bed` for the one it stands "
        "on); `object_lay_on_face {auto: true, rank}` lays it on one. `raycast`: what a ray first hits among the targets, "
        "else every object, cast from origin along direction, or through a pixel of the shown 3D view with the camera "
        "`app_state.camera` reports (`view_set` moves it): the object, instance and part (indices and ids), facet, point, "
        "`point_in_part`, normal and distance, or hit null. `distance`: between the points a and b, with delta and the "
        "horizontal distance. A target is an object (its first instance), an instance, or a part (on the first instance); "
        "with none named, the selection in the Prepare view. Points, normals and boxes are in the bed coordinates "
        "`object_list` uses, mm.",
        with_targets(object_schema({{"kind", enum_prop({"stats", "overhangs", "flat_faces", "raycast", "distance"}, "What to measure.")},
                                    {"threshold_deg", {{"type", "number"}, {"minimum", 0}, {"maximum", 90},
                                                       {"description", "overhangs: a facet counts within this angle of straight down. Default 45."}}},
                                    {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100},
                                               {"description", "overhangs: how many clusters to list. Default 10."}}},
                                    {"pixel", array_prop({{"type", "number"}}, "raycast: `[x, y]` logical pixels of the shown 3D view, from its "
                                                                               "top left corner, as `object_list {screen: true}` gives them.")},
                                    {"origin", array_prop({{"type", "number"}}, "raycast: `[x, y, z]` mm, where the ray starts. With direction.")},
                                    {"direction", array_prop({{"type", "number"}}, "raycast: `[x, y, z]`, the way the ray goes; any length but zero.")},
                                    {"a", array_prop({{"type", "number"}}, "distance: `[x, y, z]` mm.")},
                                    {"b", array_prop({{"type", "number"}}, "distance: `[x, y, z]` mm.")}},
                                   {"kind"}),
                     kEveryTarget, false),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(describe(args, ctx)); }));
    describe_command.examples = json::parse(R"json([
        {"title": "Find how much of object 0 overhangs, and where", "calls": [
            {"tool": "object_mesh_describe", "args": {"kind": "overhangs", "objects": [0], "threshold_deg": 50}}]},
        {"title": "Lay object 1 on its second largest flat face", "calls": [
            {"tool": "object_mesh_describe", "args": {"kind": "flat_faces", "objects": [1]}},
            {"tool": "object_lay_on_face", "args": {"object": 1, "auto": true, "rank": 1}}]}])json");
    catalog.add(std::move(describe_command));

    NativeCommand convert = reaching(
        {"select_targets"},
        with_target_ids(mutate_tool(
            "object_convert_units", L("Convert units"),
            "Scale objects modelled in other units to millimeters, or back, as the object menu's Convert from Inches, Restore "
            "to Inch, Convert from Meters and Restore to Meter do: those named, else the objects of the selection in the "
            "Prepare view. conversion `from_inch` scales by 25.4 and `from_meter` by 1000; `to_inch` and `to_meter` undo "
            "them. As in the menu, an object is offered a conversion only once, and a restore only after it: one any of whose "
            "parts is converted already, or not converted for a restore, is refused. Refused while a gizmo is open. The "
            "conversion replaces the objects: the converted ones go to the end of the object list, in the order of their "
            "indices, and are selected. One undo step. Reply: the new objects (objects), what was converted (converted), "
            "conversion, and each new object's size (sizes: [`{object, size}`]).",
            with_targets(object_schema({{"conversion", enum_prop({"from_inch", "to_inch", "from_meter", "to_meter"}, "The menu item.")}},
                                       {"conversion"}),
                         kObjects, false),
            [](const json& args, ToolContext& ctx) {
                json out = ctx.run_ui([&] { return convert_units(args); });
                settle(ctx);
                return ToolResult::ok(out);
            })));
    convert.examples = json::parse(R"json([
        {"title": "Scale an object modelled in inches to millimeters", "calls": [
            {"tool": "object_convert_units", "args": {"objects": [0], "conversion": "from_inch"}}]},
        {"title": "Undo a conversion from meters on the selected objects", "calls": [
            {"tool": "object_convert_units", "args": {"conversion": "to_meter"}}]}])json");
    catalog.add(std::move(convert));
}

}}} // namespace Slic3r::GUI::Mcp
