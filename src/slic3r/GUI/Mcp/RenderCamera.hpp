#pragma once

// view_render's camera: one of its own, built for each picture from the call's arguments, so that the user's camera
// is never read or moved and the exact matrices go back in the reply, where a pixel of the picture can be turned into
// a ray again (object_paint's pixel seeds, object_mesh_query's raycast).
//
// It speaks the app's camera terms (camera_state(), app_state.camera, view_set): Z up; elevation in degrees above the
// horizon; azimuth in degrees around Z, 0 with the eye on the +X side, -90 in front (-Y), iso being -135 at elevation
// 45; zoom in image pixels per mm at look_at's depth (everywhere, if orthographic). Seen from straight above or below,
// the azimuth is that of the side the picture's bottom faces, as camera_state() reads it. Pixels: u to the right, v
// down, (0, 0) the top-left corner of the picture. No GL.

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Point.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

struct RenderCamera
{
    static constexpr double kFovDeg = 35.; // perspective: the vertical field of view

    bool   perspective = true;
    double elevation   = 45.;   // degrees
    double azimuth     = -135.; // degrees
    Vec3d  look_at     = Vec3d::Zero();
    double zoom        = 1.; // image pixels per mm at look_at's depth
    int    width       = 1024;
    int    height      = 768;
    double near_z      = 1.;
    double far_z       = 2000.;
    double ortho_distance = 1000.; // orthographic: how far behind look_at the eye sits

    // Derived by update().
    Vec3d       position   = Vec3d::Zero();
    Vec3d       up         = Vec3d::UnitZ();
    Transform3d view       = Transform3d::Identity(); // world to eye, the eye looking down -Z
    Transform3d projection = Transform3d::Identity(); // eye to clip, OpenGL's conventions

    // The eye's distance from look_at: in perspective the one at which `zoom` holds.
    double distance() const;
    // Recomputes position, up, view and projection from the members above.
    void update();
    // Sets zoom so that every one of `points` is in the picture, `fill` of it across; look_at stays.
    void fit(const std::vector<Vec3d>& points, double fill = 0.9);
    // Sets the depth range so that every one of `points` is between the clipping planes; an orthographic eye moves back
    // to stay in front of them.
    void set_depth_range(const std::vector<Vec3d>& points);
    // The pixel `world` projects to; false when it is behind the eye.
    bool project(const Vec3d& world, Vec2d& pixel) const;
    // camera_state()'s fields (elevation, azimuth, type, look_at, position, zoom) and up, fov_deg (perspective), near,
    // far, width, height, and view_matrix and projection_matrix, row-major 4x4.
    nlohmann::json to_json() const;
};

// What a call's camera argument sets beyond the direction and projection, which read_camera() puts in the camera.
struct CameraRequest
{
    std::optional<Vec3d>  look_at;
    std::optional<double> zoom;
};

// Reads view_render's `camera` argument into `camera`: a preset direction (camera: iso, top, bottom, front, rear,
// left, right; default iso), elevation and azimuth in its place, a position the eye looks from towards look_at, an
// orbit [yaw, pitch] from there as view_set turns it, and the projection, by type ("ortho"/"perspective") or by
// projection ("orthographic"/"perspective"), default orthographic for an axis preset as the app's views. Other keys
// are ignored, so the reply's camera can come back. `frame_center` is where the camera looks without look_at, which a
// position needs to give a direction. Throws ToolFailure on a malformed value.
CameraRequest read_camera(const nlohmann::json& arg, const Vec3d& frame_center, RenderCamera& camera);

// The 8 corners of `box`.
std::vector<Vec3d> box_corners(const BoundingBoxf3& box);

}}} // namespace Slic3r::GUI::Mcp
