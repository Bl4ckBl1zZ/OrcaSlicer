#include "RenderCamera.hpp"

#include "slic3r/GUI/CommandTypes.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr double kDegToRad = 3.14159265358979323846 / 180.;

// `value` to 1/`scale`, a rounded -0 as 0.
double round_to(double value, double scale)
{
    const double r = std::round(value * scale) / scale;
    return r == 0. ? 0. : r;
}

json point_json(const Vec3d& v) { return json::array({round_to(v.x(), 1e3), round_to(v.y(), 1e3), round_to(v.z(), 1e3)}); }

json matrix_json(const Transform3d& transform)
{
    json rows = json::array();
    for (int r = 0; r < 4; ++r) {
        json row = json::array();
        for (int c = 0; c < 4; ++c)
            row.push_back(round_to(transform.matrix()(r, c), 1e6));
        rows.push_back(std::move(row));
    }
    return rows;
}

// A preset as Camera::select_view() points the app's camera, in its angles: {name, azimuth, elevation, axis view}.
struct Preset
{
    const char* name;
    double      azimuth;
    double      elevation;
    bool        axis;
};

const Preset kPresets[] = {{"iso", -135., 45., false}, {"top", -90., 90., true},   {"bottom", 90., -90., true}, {"front", -90., 0., true},
                           {"rear", 90., 0., true},    {"left", 180., 0., true}, {"right", 0., 0., true}};

double number_of(const json& arg, const char* key)
{
    const json& v = arg.at(key);
    if (!v.is_number() || !std::isfinite(v.get<double>()))
        throw ToolFailure(std::string("camera.") + key + " must be a number");
    return v.get<double>();
}

Vec3d point_of(const json& arg, const char* key)
{
    const json& v = arg.at(key);
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw ToolFailure(std::string("camera.") + key + " must be [x, y, z] in mm");
    return Vec3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

} // namespace

std::vector<Vec3d> box_corners(const BoundingBoxf3& box)
{
    std::vector<Vec3d> corners;
    corners.reserve(8);
    for (int i = 0; i < 8; ++i)
        corners.emplace_back((i & 1) ? box.max.x() : box.min.x(), (i & 2) ? box.max.y() : box.min.y(), (i & 4) ? box.max.z() : box.min.z());
    return corners;
}

double RenderCamera::distance() const
{
    if (!perspective)
        return ortho_distance;
    return double(std::max(1, height)) / (2. * std::max(zoom, 1e-9) * std::tan(0.5 * kFovDeg * kDegToRad));
}

void RenderCamera::update()
{
    const double az = azimuth * kDegToRad;
    const double el = std::clamp(elevation, -90., 90.) * kDegToRad;
    // From look_at towards the eye.
    const Vec3d back(std::cos(el) * std::cos(az), std::cos(el) * std::sin(az), std::sin(el));
    position = look_at + distance() * back;
    // Up is +Z; seen from straight above or below, the picture's bottom faces the azimuth, as Camera::select_view()
    // turns top and bottom.
    const Vec3d up_hint = std::abs(back.z()) > 0.9999 ? Vec3d(-std::cos(az), -std::sin(az), 0.) : Vec3d::UnitZ();
    const Vec3d side    = up_hint.cross(back).normalized();
    up                  = back.cross(side).normalized();

    Matrix4d v          = Matrix4d::Identity();
    v.block<1, 3>(0, 0) = side.transpose();
    v.block<1, 3>(1, 0) = up.transpose();
    v.block<1, 3>(2, 0) = back.transpose();
    v(0, 3)             = -side.dot(position);
    v(1, 3)             = -up.dot(position);
    v(2, 3)             = -back.dot(position);
    view.matrix()       = v;

    const double aspect = double(std::max(1, width)) / double(std::max(1, height));
    Matrix4d     p      = Matrix4d::Zero();
    if (perspective) {
        const double f = 1. / std::tan(0.5 * kFovDeg * kDegToRad);
        p(0, 0)        = f / aspect;
        p(1, 1)        = f;
        p(2, 2)        = (far_z + near_z) / (near_z - far_z);
        p(2, 3)        = 2. * far_z * near_z / (near_z - far_z);
        p(3, 2)        = -1.;
    } else {
        const double half_h = 0.5 * double(std::max(1, height)) / std::max(zoom, 1e-9);
        p(0, 0)             = 1. / (half_h * aspect);
        p(1, 1)             = 1. / half_h;
        p(2, 2)             = -2. / (far_z - near_z);
        p(2, 3)             = -(far_z + near_z) / (far_z - near_z);
        p(3, 3)             = 1.;
    }
    projection.matrix() = p;
}

void RenderCamera::fit(const std::vector<Vec3d>& points, double fill)
{
    if (points.empty())
        return;
    update();
    const double   aspect   = double(std::max(1, width)) / double(std::max(1, height));
    const Matrix3d rotation = view.matrix().block<3, 3>(0, 0);
    const double   tan_half = std::tan(0.5 * kFovDeg * kDegToRad);
    if (perspective) {
        const double tan_v  = tan_half * fill;
        const double tan_h  = tan_v * aspect;
        double       needed = 1.;
        for (const Vec3d& point : points) {
            const Vec3d c = rotation * (point - look_at); // x right, y up, z towards the eye
            needed        = std::max({needed, std::abs(c.x()) / tan_h + c.z(), std::abs(c.y()) / tan_v + c.z()});
        }
        zoom = double(std::max(1, height)) / (2. * needed * tan_half);
    } else {
        double half_h = 0.5;
        for (const Vec3d& point : points) {
            const Vec3d c = rotation * (point - look_at);
            half_h        = std::max({half_h, std::abs(c.y()) / fill, std::abs(c.x()) / (fill * aspect)});
        }
        zoom = double(std::max(1, height)) / (2. * half_h);
    }
    update();
}

void RenderCamera::set_depth_range(const std::vector<Vec3d>& points)
{
    update();
    const Matrix3d rotation = view.matrix().block<3, 3>(0, 0);
    // Along the axis towards the eye, from look_at.
    double min_c = std::numeric_limits<double>::max();
    double max_c = std::numeric_limits<double>::lowest();
    for (const Vec3d& point : points) {
        const double c = (rotation * (point - look_at)).z();
        min_c          = std::min(min_c, c);
        max_c          = std::max(max_c, c);
    }
    if (points.empty()) {
        min_c = -100.;
        max_c = 100.;
    }
    const double pad = std::max(1., 0.05 * (max_c - min_c));
    if (!perspective)
        ortho_distance = std::max(ortho_distance, max_c + 2. * pad);
    const double d = distance();
    // A point's depth in front of the eye is d - c.
    near_z = std::max({d - max_c - pad, 0.002 * (d - min_c + pad), 0.05});
    far_z  = std::max(d - min_c + pad, near_z + 1.);
    update();
}

bool RenderCamera::project(const Vec3d& world, Vec2d& pixel) const
{
    const Eigen::Vector4d clip = projection.matrix() * view.matrix() * Eigen::Vector4d(world.x(), world.y(), world.z(), 1.);
    if (clip.w() <= 1e-9)
        return false;
    pixel = Vec2d((clip.x() / clip.w() * 0.5 + 0.5) * width, (0.5 - clip.y() / clip.w() * 0.5) * height);
    return true;
}

json RenderCamera::to_json() const
{
    // The angles as camera_state() reads them from the eye's place.
    const Vec3d  offset = position - look_at;
    Vec3d        flat(offset.x(), offset.y(), 0.);
    if (flat.norm() < 1e-6 * offset.norm())
        flat = -up;
    const double el = std::asin(std::clamp(offset.z() / offset.norm(), -1., 1.)) / kDegToRad;
    const double az = std::remainder(std::atan2(flat.y(), flat.x()) / kDegToRad, 360.);
    json out{{"elevation", round_to(el, 1e2)},
             {"azimuth", round_to(az, 1e2)},
             {"type", perspective ? "perspective" : "ortho"},
             {"look_at", point_json(look_at)},
             {"position", point_json(position)},
             {"zoom", round_to(zoom, 1e4)},
             {"up", json::array({round_to(up.x(), 1e6), round_to(up.y(), 1e6), round_to(up.z(), 1e6)})},
             {"near", round_to(near_z, 1e3)},
             {"far", round_to(far_z, 1e3)},
             {"width", width},
             {"height", height},
             {"view_matrix", matrix_json(view)},
             {"projection_matrix", matrix_json(projection)}};
    if (perspective)
        out["fov_deg"] = kFovDeg;
    return out;
}

CameraRequest read_camera(const json& arg, const Vec3d& frame_center, RenderCamera& camera)
{
    CameraRequest request;
    if (arg.is_null())
        return request;
    if (!arg.is_object())
        throw ToolFailure("camera must be an object");
    const std::string preset_name = arg.contains("camera") ? arg["camera"].get<std::string>() : std::string("iso");
    const Preset*     preset      = nullptr;
    for (const Preset& p : kPresets)
        if (preset_name == p.name)
            preset = &p;
    if (preset == nullptr)
        throw ToolFailure("camera.camera must be iso, top, bottom, front, rear, left or right");
    camera.azimuth     = preset->azimuth;
    camera.elevation   = preset->elevation;
    camera.perspective = !preset->axis;
    if (arg.contains("elevation") || arg.contains("azimuth")) {
        if (!(arg.contains("elevation") && arg.contains("azimuth")))
            throw ToolFailure("camera.elevation and camera.azimuth go together");
        camera.elevation = number_of(arg, "elevation");
        camera.azimuth   = number_of(arg, "azimuth");
        if (camera.elevation < -90. || camera.elevation > 90.)
            throw ToolFailure("camera.elevation must be from -90 to 90");
        camera.perspective = true;
    }
    if (arg.contains("look_at"))
        request.look_at = point_of(arg, "look_at");
    if (arg.contains("position")) {
        const Vec3d offset = point_of(arg, "position") - request.look_at.value_or(frame_center);
        if (offset.norm() < 1e-6)
            throw ToolFailure("camera.position must differ from the point the camera looks at");
        const Vec3d flat(offset.x(), offset.y(), 0.);
        camera.elevation = std::asin(std::clamp(offset.z() / offset.norm(), -1., 1.)) / kDegToRad;
        // Seen from straight above or below, the direction keeps the azimuth it had.
        if (flat.norm() >= 1e-6 * offset.norm())
            camera.azimuth = std::atan2(flat.y(), flat.x()) / kDegToRad;
        camera.perspective = true;
    }
    if (arg.contains("orbit")) {
        const json& orbit = arg["orbit"];
        if (!orbit.is_array() || orbit.size() != 2 || !orbit[0].is_number() || !orbit[1].is_number())
            throw ToolFailure("camera.orbit must be [yaw, pitch] in degrees");
        // As view_set's orbit: yaw counterclockwise seen from above, pitch up, a degree short of straight up or down.
        camera.azimuth += orbit[0].get<double>();
        camera.elevation = std::clamp(camera.elevation + orbit[1].get<double>(), -89., 89.);
    }
    if (arg.contains("type"))
        camera.perspective = arg["type"].get<std::string>() == "perspective";
    if (arg.contains("projection"))
        camera.perspective = arg["projection"].get<std::string>() == "perspective";
    if (arg.contains("zoom")) {
        const double zoom = number_of(arg, "zoom");
        if (zoom <= 0.)
            throw ToolFailure("camera.zoom must be above 0");
        request.zoom = zoom;
    }
    camera.azimuth = std::remainder(camera.azimuth, 360.);
    return request;
}

}}} // namespace Slic3r::GUI::Mcp
