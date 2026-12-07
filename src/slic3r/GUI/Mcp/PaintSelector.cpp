#include "PaintSelector.hpp"

#include "slic3r/GUI/CommandTypes.hpp"

#include "libslic3r/AABBMesh.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <Eigen/Geometry>

#include <cmath>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp { namespace Paint {

using nlohmann::json;

FacetPaint::Transforms PaintTarget::transforms() const
{
    FacetPaint::Transforms t;
    t.volume   = volume->get_matrix();
    t.instance = instance;
    return t;
}

Transform3d PaintTarget::world_from_mesh() const { return instance * volume->get_matrix(); }

namespace {

const char* const kGrammar = "Every selector is an object of exactly one key, as object_paint's description gives them.";

[[noreturn]] void bad(const std::string& path, const std::string& what, const std::string& hint = kGrammar)
{
    throw ToolFailure("`" + path + "` " + what, {{"code", "invalid_argument"}, {"hint", hint}});
}

std::string child(const std::string& path, const std::string& key) { return path + "." + key; }
std::string index(const std::string& path, std::size_t i) { return path + "[" + std::to_string(i) + "]"; }

bool has(const json& obj, const char* key) { return obj.contains(key) && !obj[key].is_null(); }

const json& member(const json& obj, const char* key, const std::string& path)
{
    if (!has(obj, key))
        bad(path, std::string("needs `") + key + "`.");
    return obj[key];
}

void only_keys(const json& obj, const std::string& path, std::initializer_list<const char*> allowed)
{
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        bool known = false;
        for (const char* key : allowed)
            known = known || it.key() == key;
        if (known)
            continue;
        std::string list;
        for (const char* key : allowed)
            list += (list.empty() ? "" : ", ") + std::string(key);
        bad(path, "has an unknown member `" + it.key() + "`. It takes: " + list + ".");
    }
}

double number(const json& value, const std::string& path)
{
    if (!value.is_number())
        bad(path, "must be a number (got " + value.dump() + ").");
    const double v = value.get<double>();
    if (!std::isfinite(v))
        bad(path, "must be finite.");
    return v;
}

double number(const json& obj, const char* key, const std::string& path) { return number(member(obj, key, path), child(path, key)); }

double positive(const json& obj, const char* key, const std::string& path)
{
    const double v = number(obj, key, path);
    if (!(v > 0.))
        bad(child(path, key), "must be more than 0.");
    return v;
}

double within(const json& obj, const char* key, const std::string& path, double low, double high)
{
    const double v = number(obj, key, path);
    if (v < low || v > high)
        bad(child(path, key), "must be within " + std::to_string(int(low)) + " to " + std::to_string(int(high)) + ".");
    return v;
}

Vec3d vec3(const json& value, const std::string& path)
{
    if (!value.is_array() || value.size() != 3)
        bad(path, "must be [x, y, z] (got " + value.dump() + ").");
    return Vec3d(number(value[0], index(path, 0)), number(value[1], index(path, 1)), number(value[2], index(path, 2)));
}

Vec3d vec3(const json& obj, const char* key, const std::string& path) { return vec3(member(obj, key, path), child(path, key)); }

Vec3d direction(const json& obj, const char* key, const std::string& path)
{
    const Vec3d v = vec3(obj, key, path);
    if (v.norm() < 1e-12)
        bad(child(path, key), "must not be zero.");
    return v;
}

FrameKind frame_of(const json& obj, const std::string& path)
{
    if (!has(obj, "frame"))
        return FrameKind::World;
    const json& frame = obj["frame"];
    if (frame == "world")
        return FrameKind::World;
    if (frame == "object")
        return FrameKind::Object;
    bad(child(path, "frame"), "must be \"world\" or \"object\" (got " + frame.dump() + ").");
}

int part_of(const json& obj, const std::string& path)
{
    if (!has(obj, "part"))
        return -1;
    const json& part = obj["part"];
    if (!part.is_number_integer() || part.get<long long>() < 0 || part.get<long long>() > 1000000)
        bad(child(path, "part"), "must be a part index, as object_list numbers an object's parts (got " + part.dump() + ").");
    return part.get<int>();
}

void must_be_object(const json& value, const std::string& path)
{
    if (!value.is_object())
        bad(path, "must be an object (got " + value.dump() + ").");
}

SeedSpec parse_seed(const json& value, const std::string& path, FrameKind default_frame, bool bare_point)
{
    SeedSpec seed;
    seed.path  = path;
    seed.frame = default_frame;
    if (bare_point && value.is_array()) {
        seed.point = vec3(value, path);
        return seed;
    }
    if (!value.is_object())
        bad(path, "must be a seed: {point: [x, y, z]}, {ray: {origin, direction}}, {facet: n} or {pixel: [u, v]} (got " +
                      value.dump() + ").");
    if (has(value, "point")) {
        only_keys(value, path, {"point", "frame"});
        seed.point = vec3(value, "point", path);
        if (has(value, "frame"))
            seed.frame = frame_of(value, path);
    } else if (has(value, "ray")) {
        only_keys(value, path, {"ray", "frame"});
        const std::string ray = child(path, "ray");
        must_be_object(value["ray"], ray);
        only_keys(value["ray"], ray, {"origin", "direction"});
        seed.type  = SeedSpec::Type::Ray;
        seed.point = vec3(value["ray"], "origin", ray);
        seed.dir   = direction(value["ray"], "direction", ray).normalized();
        if (has(value, "frame"))
            seed.frame = frame_of(value, path);
    } else if (has(value, "facet")) {
        only_keys(value, path, {"facet", "part"});
        const json& facet = value["facet"];
        if (!facet.is_number_integer() || facet.get<long long>() < 0 || facet.get<long long>() > 2147483647LL)
            bad(child(path, "facet"), "must be a facet index, 0 or more (got " + facet.dump() + ").");
        seed.type  = SeedSpec::Type::Facet;
        seed.facet = facet.get<int>();
        seed.part  = part_of(value, path);
    } else if (has(value, "pixel")) {
        only_keys(value, path, {"pixel", "camera"});
        const json& pixel = value["pixel"];
        if (!pixel.is_array() || pixel.size() != 2)
            bad(child(path, "pixel"), "must be [u, v] (got " + pixel.dump() + ").");
        seed.type   = SeedSpec::Type::Pixel;
        seed.pixel  = Vec2d(number(pixel[0], index(child(path, "pixel"), 0)), number(pixel[1], index(child(path, "pixel"), 1)));
        seed.camera = value.value("camera", json());
        if (!seed.camera.is_null())
            must_be_object(seed.camera, child(path, "camera"));
        seed.frame = FrameKind::World;
    } else
        bad(path, "must have one of `point`, `ray`, `facet` or `pixel` (got " + value.dump() + ").");
    return seed;
}

SelectorSpec parse_node(const json& value, const std::string& path, int depth, bool top_level, bool top_and)
{
    using K = SelectorSpec::Kind;
    if (depth > 32)
        bad(path, "is nested more than 32 levels deep.");
    if (!value.is_object())
        bad(path, "must be a selector such as {all: true} or {box: {...}} (got " + value.dump() + ").");
    if (value.size() != 1) {
        std::string keys;
        for (auto it = value.begin(); it != value.end(); ++it)
            keys += (keys.empty() ? "" : ", ") + it.key();
        bad(path, "must have exactly one key (got " + std::to_string(value.size()) + (keys.empty() ? "" : ": " + keys) + ").",
            "Combine conditions with {and: [...]} or {or: [...]}, and give frame inside the condition, as "
            "{box: {min, max, frame: \"object\"}}.");
    }
    const std::string key = value.begin().key();
    const json&       v   = value.begin().value();
    const std::string p   = child(path, key);
    SelectorSpec      out;
    out.path = p;

    if (key == "all") {
        if (v != true)
            bad(p, "must be true.");
        out.kind = K::All;
    } else if (key == "facets") {
        out.kind       = K::Facets;
        const json* ids = &v;
        if (v.is_object()) {
            only_keys(v, p, {"ids", "part"});
            ids      = &member(v, "ids", p);
            out.part = part_of(v, p);
        }
        if (!ids->is_array() || ids->empty())
            bad(p, "must be a list of facet indices, or {ids: [...], part: n}.");
        for (std::size_t i = 0; i < ids->size(); ++i) {
            const json& id = (*ids)[i];
            if (!id.is_number_integer() || id.get<long long>() < 0 || id.get<long long>() > 2147483647LL)
                bad(index(p, i), "must be a facet index, 0 or more (got " + id.dump() + ").");
            out.ids.push_back(id.get<int>());
        }
    } else if (key == "normal") {
        must_be_object(v, p);
        only_keys(v, p, {"direction", "max_angle_deg", "frame"});
        out.kind  = K::Normal;
        out.a     = direction(v, "direction", p);
        out.x     = within(v, "max_angle_deg", p, 0., 180.);
        out.frame = frame_of(v, p);
    } else if (key == "overhang") {
        must_be_object(v, p);
        only_keys(v, p, {"threshold_deg", "up"});
        out.kind = K::Overhang;
        out.x    = within(v, "threshold_deg", p, 0., 90.);
        out.a    = has(v, "up") ? direction(v, "up", p) : Vec3d(Vec3d::UnitZ());
    } else if (key == "z_range") {
        must_be_object(v, p);
        only_keys(v, p, {"min", "max", "frame"});
        out.kind = K::ZRange;
        out.x    = number(v, "min", p);
        out.y    = number(v, "max", p);
        if (out.x > out.y)
            bad(p, "needs min no more than max.");
        out.frame = frame_of(v, p);
    } else if (key == "slab") {
        must_be_object(v, p);
        only_keys(v, p, {"normal", "min", "max", "frame"});
        out.kind = K::Slab;
        out.a    = direction(v, "normal", p).normalized();
        out.x    = number(v, "min", p);
        out.y    = number(v, "max", p);
        if (out.x > out.y)
            bad(p, "needs min no more than max.");
        out.frame = frame_of(v, p);
    } else if (key == "halfspace") {
        must_be_object(v, p);
        only_keys(v, p, {"point", "normal", "frame"});
        out.kind  = K::HalfSpace;
        out.a     = vec3(v, "point", p);
        out.b     = direction(v, "normal", p);
        out.frame = frame_of(v, p);
    } else if (key == "box") {
        must_be_object(v, p);
        out.frame = frame_of(v, p);
        if (has(v, "center") || has(v, "size")) {
            only_keys(v, p, {"center", "size", "rotation_deg", "frame"});
            out.kind = K::OrientedBox;
            out.a    = vec3(v, "center", p);
            out.b    = vec3(v, "size", p);
            if ((out.b.array() < 0.).any())
                bad(child(p, "size"), "must not be negative.");
            const Vec3d r = has(v, "rotation_deg") ? Vec3d(vec3(v, "rotation_deg", p) * (PI / 180.)) : Vec3d(Vec3d::Zero());
            // As an instance's rotation: about X, then Y, then Z.
            out.rotation = (Eigen::AngleAxisd(r.z(), Vec3d::UnitZ()) * Eigen::AngleAxisd(r.y(), Vec3d::UnitY()) *
                            Eigen::AngleAxisd(r.x(), Vec3d::UnitX()))
                               .toRotationMatrix();
        } else {
            only_keys(v, p, {"min", "max", "frame"});
            out.kind = K::Box;
            out.a    = vec3(v, "min", p);
            out.b    = vec3(v, "max", p);
            if ((out.a.array() > out.b.array()).any())
                bad(p, "needs min no more than max in every coordinate.");
        }
    } else if (key == "sphere") {
        must_be_object(v, p);
        only_keys(v, p, {"center", "radius", "frame"});
        out.kind  = K::Sphere;
        out.a     = vec3(v, "center", p);
        out.x     = positive(v, "radius", p);
        out.frame = frame_of(v, p);
    } else if (key == "cylinder") {
        must_be_object(v, p);
        only_keys(v, p, {"base", "axis", "radius", "height", "frame"});
        out.kind  = K::Cylinder;
        out.a     = vec3(v, "base", p);
        out.b     = direction(v, "axis", p);
        out.x     = positive(v, "radius", p);
        out.y     = has(v, "height") ? positive(v, "height", p) : out.b.norm();
        out.frame = frame_of(v, p);
    } else if (key == "capsule") {
        must_be_object(v, p);
        only_keys(v, p, {"a", "b", "radius", "frame"});
        out.kind  = K::Capsule;
        out.a     = vec3(v, "a", p);
        out.b     = vec3(v, "b", p);
        out.x     = positive(v, "radius", p);
        out.frame = frame_of(v, p);
    } else if (key == "stroke") {
        must_be_object(v, p);
        only_keys(v, p, {"path", "radius", "frame", "connected_only"});
        out.kind  = K::Stroke;
        out.frame = frame_of(v, p);
        out.x     = positive(v, "radius", p);
        if (has(v, "connected_only")) {
            if (!v["connected_only"].is_boolean())
                bad(child(p, "connected_only"), "must be true or false.");
            out.flag = v["connected_only"].get<bool>();
        }
        const json& points = member(v, "path", p);
        if (!points.is_array() || points.empty())
            bad(child(p, "path"), "must be a list of points [x, y, z] or seeds.");
        for (std::size_t i = 0; i < points.size(); ++i)
            out.seeds.push_back(parse_seed(points[i], index(child(p, "path"), i), out.frame, true));
    } else if (key == "connected" || key == "same_state") {
        must_be_object(v, p);
        only_keys(v, p, {"seed", "angle_deg"});
        out.kind = key == "connected" ? K::Connected : K::SameState;
        out.x    = key == "connected" ? 30. : -1.;
        if (has(v, "angle_deg"))
            out.x = within(v, "angle_deg", p, 0., 180.);
        out.seeds.push_back(parse_seed(member(v, "seed", p), child(p, "seed"), FrameKind::World, false));
        if (key == "same_state" && !top_level && !top_and)
            bad(p, "(bucket fill) is only the whole selector or one of a top-level and's.",
                "Write {and: [{same_state: ...}, <the other conditions>]}.");
    } else if (key == "and" || key == "or") {
        out.kind = key == "and" ? K::And : K::Or;
        if (!v.is_array() || v.empty())
            bad(p, "must be a list of selectors.");
        for (std::size_t i = 0; i < v.size(); ++i)
            out.children.push_back(parse_node(v[i], index(p, i), depth + 1, false, top_level && key == "and"));
    } else if (key == "not") {
        out.kind = K::Not;
        out.children.push_back(parse_node(v, p, depth + 1, false, false));
    } else
        bad(path, "has an unknown selector `" + key + "`.",
            "The selectors: all, facets, normal, overhang, z_range, slab, halfspace, box, sphere, cylinder, capsule, stroke, "
            "connected, same_state, and, or, not.");
    return out;
}

template<class Spec, class Seed> void collect_seeds(Spec& spec, std::vector<Seed*>& out)
{
    for (auto& seed : spec.seeds)
        out.push_back(&seed);
    for (auto& c : spec.children)
        collect_seeds(c, out);
}

// A 4x4 matrix given as four rows or 16 numbers, row-major.
bool read_matrix(const json& value, Matrix4d& out)
{
    if (!value.is_array())
        return false;
    if (value.size() == 4) {
        for (int r = 0; r < 4; ++r) {
            if (!value[r].is_array() || value[r].size() != 4)
                return false;
            for (int c = 0; c < 4; ++c) {
                if (!value[r][c].is_number())
                    return false;
                out(r, c) = value[r][c].get<double>();
            }
        }
        return true;
    }
    if (value.size() != 16)
        return false;
    for (int i = 0; i < 16; ++i) {
        if (!value[i].is_number())
            return false;
        out(i / 4, i % 4) = value[i].get<double>();
    }
    return true;
}

Vec3d facet_normal(const indexed_triangle_set& its, int facet)
{
    const auto& f = its.indices[std::size_t(facet)];
    const Vec3d a = its.vertices[f[0]].cast<double>(), b = its.vertices[f[1]].cast<double>(), c = its.vertices[f[2]].cast<double>();
    return (b - a).cross(c - a).normalized();
}

Vec3d facet_centroid(const indexed_triangle_set& its, int facet)
{
    const auto& f = its.indices[std::size_t(facet)];
    return (its.vertices[f[0]] + its.vertices[f[1]] + its.vertices[f[2]]).cast<double>() / 3.;
}

Vec3d transform_normal(const Transform3d& m, const Vec3d& n) { return (m.linear().inverse().transpose() * n).normalized(); }

// A seed's position or direction in the world frame, seen through `t`'s instance.
Vec3d world_point(const PaintTarget& t, FrameKind frame, const Vec3d& p) { return frame == FrameKind::Object ? Vec3d(t.instance * p) : p; }
Vec3d world_dir(const PaintTarget& t, FrameKind frame, const Vec3d& d)
{
    return frame == FrameKind::Object ? Vec3d((t.instance.linear() * d).normalized()) : d;
}

std::size_t target_of_part(const std::vector<PaintTarget>& targets, int part, const std::string& path)
{
    for (std::size_t i = 0; i < targets.size(); ++i)
        if (targets[i].vol_idx == part)
            return i;
    bad(child(path, "part"), "is " + std::to_string(part) + ", which is not a part painted by this call.",
        "Name a model part of the object the call paints, as object_list numbers them.");
}

} // namespace

SelectorSpec parse_selector(const json& value, const std::string& path) { return parse_node(value, path, 0, true, false); }

std::pair<Vec3d, Vec3d> matrix_camera_ray(const json& camera, const Vec2d& pixel, const std::string& path)
{
    const char* const hint = "Pass the camera a screenshot gave unchanged, or leave it out to use the 3D view as it is.";
    Matrix4d          view, projection;
    if (!camera.contains("view_matrix") || !read_matrix(camera["view_matrix"], view) || !camera.contains("projection_matrix") ||
        !read_matrix(camera["projection_matrix"], projection))
        bad(path, "needs view_matrix and projection_matrix, 4x4 and row-major.", hint);
    if (!camera.contains("width") || !camera.contains("height") || !camera["width"].is_number() || !camera["height"].is_number())
        bad(path, "needs width and height, the picture's size in pixels.", hint);
    const double width = camera["width"].get<double>(), height = camera["height"].get<double>();
    if (!(width > 0.) || !(height > 0.))
        bad(path, "has a width or height that is not more than 0.", hint);
    if (pixel.x() < 0. || pixel.y() < 0. || pixel.x() > width || pixel.y() > height)
        bad(path, "is a picture of " + std::to_string(int(width)) + " x " + std::to_string(int(height)) +
                      " pixels, which the pixel is outside.",
            "A pixel is [u, v]: u to the right and v down from the picture's top-left corner.");
    const Matrix4d pv = projection * view;
    if (std::abs(pv.determinant()) < 1e-300)
        bad(path, "has a view and projection that see nothing (a singular matrix).", hint);
    const Matrix4d  inverse = pv.inverse();
    const double    ndc_x   = 2. * pixel.x() / width - 1.;
    const double    ndc_y   = 1. - 2. * pixel.y() / height;
    Eigen::Vector4d near_p  = inverse * Eigen::Vector4d(ndc_x, ndc_y, -1., 1.);
    Eigen::Vector4d far_p   = inverse * Eigen::Vector4d(ndc_x, ndc_y, 1., 1.);
    near_p /= near_p.w();
    far_p /= far_p.w();
    return {Vec3d(near_p.head<3>()), Vec3d((far_p.head<3>() - near_p.head<3>()).normalized())};
}

bool has_seeds(const SelectorSpec& spec)
{
    std::vector<const SeedSpec*> seeds;
    collect_seeds(spec, seeds);
    return !seeds.empty();
}

void resolve_seeds(SelectorSpec& spec, const std::vector<PaintTarget>& targets, const PixelRay& pixel_ray)
{
    // A facets selector of one part names a part painted.
    std::function<void(const SelectorSpec&)> check_parts = [&](const SelectorSpec& s) {
        if (s.kind == SelectorSpec::Kind::Facets && s.part >= 0)
            target_of_part(targets, s.part, s.path);
        for (const SelectorSpec& c : s.children)
            check_parts(c);
    };
    check_parts(spec);

    std::vector<SeedSpec*> seeds;
    collect_seeds(spec, seeds);
    std::map<const ModelVolume*, std::unique_ptr<AABBMesh>> trees;
    const auto tree = [&trees](const ModelVolume* v) -> const AABBMesh& {
        std::unique_ptr<AABBMesh>& slot = trees[v];
        if (!slot)
            slot = std::make_unique<AABBMesh>(v->mesh().its);
        return *slot;
    };

    for (SeedSpec* seed : seeds) {
        std::optional<SeedHit> best;
        if (seed->type == SeedSpec::Type::Facet) {
            std::size_t which = 0;
            if (seed->part >= 0)
                which = target_of_part(targets, seed->part, seed->path);
            else if (targets.size() != 1)
                bad(seed->path, "is a facet of one part, and this call paints " + std::to_string(targets.size()) + ".",
                    "Give the seed the facet's part, {facet: n, part: p}, or paint only that part.");
            const PaintTarget&          t   = targets[which];
            const indexed_triangle_set& its = t.volume->mesh().its;
            if (seed->facet >= int(its.indices.size()))
                bad(child(seed->path, "facet"), "is out of range: part " + std::to_string(t.vol_idx) + " has " +
                                                    std::to_string(its.indices.size()) + " facets.");
            const Transform3d m = t.world_from_mesh();
            SeedHit           hit;
            hit.target = which;
            hit.facet  = seed->facet;
            hit.point  = m * facet_centroid(its, seed->facet);
            hit.normal = transform_normal(m, facet_normal(its, seed->facet));
            best       = hit;
        } else if (seed->type == SeedSpec::Type::Point) {
            for (std::size_t i = 0; i < targets.size(); ++i) {
                const PaintTarget& t = targets[i];
                const Transform3d  m = t.world_from_mesh();
                const Vec3d        p = world_point(t, seed->frame, seed->point);
                int                facet = -1;
                Vec3d              closest;
                tree(t.volume).squared_distance(m.inverse() * p, facet, closest);
                if (facet < 0)
                    continue;
                const Vec3d  on = m * closest;
                const double d  = (on - p).norm();
                if (!best || d < best->distance) {
                    SeedHit hit;
                    hit.target   = i;
                    hit.facet    = facet;
                    hit.point    = on;
                    hit.normal   = transform_normal(m, facet_normal(t.volume->mesh().its, facet));
                    hit.distance = d;
                    best         = hit;
                }
            }
        } else {
            if (seed->type == SeedSpec::Type::Pixel) {
                std::tie(seed->point, seed->dir) = pixel_ray(seed->pixel, seed->camera, seed->path);
                seed->frame                      = FrameKind::World;
            }
            // A ray in the world frame is tried on every instance of the object, as a picture shows them all and paint
            // is the object's; the hit is then where that facet point is in the instance painted through.
            for (std::size_t i = 0; i < targets.size(); ++i) {
                const PaintTarget&       t         = targets[i];
                const Transform3d        to_target = t.world_from_mesh();
                std::vector<Transform3d> placements;
                if (seed->frame == FrameKind::Object)
                    placements.push_back(to_target);
                else
                    for (const ModelInstance* instance : t.object->instances)
                        placements.push_back(instance->get_matrix() * t.volume->get_matrix());
                const Vec3d o = world_point(t, seed->frame, seed->point);
                const Vec3d d = world_dir(t, seed->frame, seed->dir);
                for (const Transform3d& m : placements) {
                    const Transform3d          inv = m.inverse();
                    const AABBMesh::hit_result h   = tree(t.volume).query_ray_hit(inv * o, (inv.linear() * d).normalized());
                    if (!h.is_hit())
                        continue;
                    const double dist = (m * h.position() - o).norm();
                    if (!best || dist < best->distance) {
                        SeedHit hit;
                        hit.target   = i;
                        hit.facet    = h.face();
                        hit.point    = to_target * h.position();
                        hit.normal   = transform_normal(to_target, facet_normal(t.volume->mesh().its, h.face()));
                        hit.distance = dist;
                        best         = hit;
                    }
                }
            }
            if (!best)
                throw ToolFailure("`" + seed->path + "`: the " + (seed->type == SeedSpec::Type::Pixel ? "pixel's ray" : "ray") +
                                      " hits no part this call paints.",
                                  {{"code", "seed_missed"},
                                   {"hint", seed->type == SeedSpec::Type::Pixel ?
                                                "Check the pixel against the 3D view or the picture the camera took (u to the "
                                                "right, v down from the top-left corner), and that it shows the object painted." :
                                                "Aim the ray at the part from outside it, or give a point seed."}});
        }
        if (!best)
            bad(seed->path, "lands on no part this call paints.");
        seed->hit = best;
    }
}

json seeds_json(const SelectorSpec& spec, const std::vector<PaintTarget>& targets)
{
    std::vector<const SeedSpec*> seeds;
    collect_seeds(spec, seeds);
    const auto r   = [](double v) { return std::round(v * 1e3) / 1e3 + 0.; };
    json       out = json::array();
    for (const SeedSpec* s : seeds) {
        static const char* const kTypes[] = {"point", "ray", "facet", "pixel"};
        json e{{"path", s->path}, {"type", kTypes[int(s->type)]}};
        if (s->hit) {
            e["part"]   = targets[s->hit->target].vol_idx;
            e["facet"]  = s->hit->facet;
            e["point"]  = {r(s->hit->point.x()), r(s->hit->point.y()), r(s->hit->point.z())};
            e["normal"] = {r(s->hit->normal.x()), r(s->hit->normal.y()), r(s->hit->normal.z())};
            if (s->type == SeedSpec::Type::Point)
                e["snap_distance_mm"] = r(s->hit->distance);
        }
        out.push_back(std::move(e));
    }
    return out;
}

namespace {

using FacetPaint::Selector;

FacetPaint::Frame fp_frame(FrameKind frame) { return frame == FrameKind::Object ? FacetPaint::Frame::Object : FacetPaint::Frame::World; }

Selector compile_node(const SelectorSpec& s, const std::vector<PaintTarget>& targets, std::size_t ti)
{
    using K                     = SelectorSpec::Kind;
    const PaintTarget&      t   = targets[ti];
    const FacetPaint::Frame fr  = fp_frame(s.frame);
    const auto seed_here        = [&](const SeedSpec& seed) { return seed.hit && seed.hit->target == ti; };
    // The seed's facet is known: aim a short ray at the hit from just outside that facet, nudged toward its centroid, so
    // a hit on an edge or a corner cannot land on a neighbour.
    const auto fp_seed = [&](const SeedSpec& seed) {
        if (seed.type == SeedSpec::Type::Facet)
            return FacetPaint::Seed::on_facet(seed.hit->facet);
        const Vec3d centroid = t.world_from_mesh() * facet_centroid(t.volume->mesh().its, seed.hit->facet);
        const Vec3d n        = seed.hit->normal;
        const Vec3d p        = seed.hit->point + 0.01 * (centroid - seed.hit->point);
        return FacetPaint::Seed::along_ray(p + 0.05 * n, -n, FacetPaint::Frame::World);
    };
    switch (s.kind) {
    case K::All: return Selector::all();
    case K::Facets: {
        if (s.part >= 0 && s.part != t.vol_idx)
            return Selector::none();
        const std::size_t n = t.volume->mesh().its.indices.size();
        for (std::size_t i = 0; i < s.ids.size(); ++i)
            if (std::size_t(s.ids[i]) >= n)
                bad(index(s.path, i), "is " + std::to_string(s.ids[i]) + ", out of range: part " + std::to_string(t.vol_idx) +
                                          " has " + std::to_string(n) + " facets.",
                    "A facet index is of one part's mesh; with several parts painted, give {facets: {ids: [...], part: p}}.");
        return Selector::facets(s.ids);
    }
    case K::Normal: return Selector::normal(s.a, s.x, fr);
    case K::Overhang: return Selector::overhang(s.x, s.a, FacetPaint::Frame::World);
    case K::ZRange: return Selector::slab(Vec3d::UnitZ(), s.x, s.y, fr);
    case K::Slab: return Selector::slab(s.a, s.x, s.y, fr);
    case K::HalfSpace: return Selector::halfspace(s.a, s.b, fr);
    case K::Box: return Selector::box(s.a, s.b, fr);
    case K::OrientedBox: return Selector::oriented_box(s.a, s.rotation, s.b * 0.5, fr);
    case K::Sphere: return Selector::sphere(s.a, s.x, fr);
    case K::Cylinder: return Selector::cylinder(s.a, s.b, s.y, s.x, fr);
    case K::Capsule: return Selector::capsule(s.a, s.b, s.x, fr);
    case K::Stroke: {
        std::vector<FacetPaint::Seed> path;
        for (const SeedSpec& seed : s.seeds)
            if (seed_here(seed))
                path.push_back(fp_seed(seed));
        return path.empty() ? Selector::none() : Selector::stroke(std::move(path), s.x, s.flag);
    }
    case K::Connected: return seed_here(s.seeds.front()) ? Selector::connected(fp_seed(s.seeds.front()), s.x) : Selector::none();
    case K::SameState: return seed_here(s.seeds.front()) ? Selector::same_state(fp_seed(s.seeds.front()), s.x) : Selector::none();
    case K::And:
    case K::Or: {
        Selector out = compile_node(s.children.front(), targets, ti);
        for (std::size_t i = 1; i < s.children.size(); ++i)
            out = s.kind == K::And ? (std::move(out) && compile_node(s.children[i], targets, ti)) :
                                     (std::move(out) || compile_node(s.children[i], targets, ti));
        return out;
    }
    case K::Not: return !compile_node(s.children.front(), targets, ti);
    }
    return Selector::all();
}

} // namespace

FacetPaint::Selector compile(const SelectorSpec& spec, const std::vector<PaintTarget>& targets, std::size_t target)
{
    try {
        return compile_node(spec, targets, target);
    } catch (const Slic3r::InvalidArgument& e) {
        throw ToolFailure(std::string("`selector`: ") + e.what(), {{"code", "invalid_argument"}});
    }
}

}}}} // namespace Slic3r::GUI::Mcp::Paint
