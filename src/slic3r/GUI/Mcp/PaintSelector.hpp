#pragma once

// The selector of object_paint's rule form: a JSON expression parsed and checked here, then compiled per painted part
// into a FacetPaint::Selector (libslic3r/FacetPaint.hpp), which does the painting.
//
// Positions and directions in a selector are in one of two frames: "world", the 3D view's (mm, as object_list's boxes
// and the input tools' points are), the default; or "object", the object's own coordinates, before its instance's
// placement, rotation and scale. A seed (a point on the surface, for smart fill, bucket fill and strokes) is placed
// once against every painted part, so it paints only the part it lands on.
//
// Nothing here touches wx; resolve_seeds() reads the model, so it runs where the model may be read (the UI thread).

#include "libslic3r/FacetPaint.hpp"
#include "libslic3r/Point.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
class ModelObject;
class ModelVolume;
namespace GUI { namespace Mcp { namespace Paint {

enum class FrameKind { World, Object };

// One model part to paint, seen through one instance of its object.
struct PaintTarget
{
    ModelObject* object   = nullptr;
    int          obj_idx  = -1;
    ModelVolume* volume   = nullptr;
    int          vol_idx  = -1; // the part's index in its object, as object_list numbers parts
    int          inst_idx = 0;
    Transform3d  instance = Transform3d::Identity(); // ModelInstance::get_matrix()

    FacetPaint::Transforms transforms() const;
    // The part's mesh to the 3D view: the instance's matrix after the part's.
    Transform3d world_from_mesh() const;
};

// Where a seed landed.
struct SeedHit
{
    std::size_t target   = 0;  // index into the targets
    int         facet    = -1; // facet of that part's mesh
    Vec3d       point    = Vec3d::Zero(); // world frame
    Vec3d       normal   = Vec3d::Zero(); // world frame
    double      distance = 0.; // a point seed: from the given point to the surface (mm); a ray: along the ray
};

struct SeedSpec
{
    enum class Type { Point, Ray, Facet, Pixel };
    Type                   type = Type::Point;
    std::string            path; // "selector.connected.seed", for messages
    Vec3d                  point = Vec3d::Zero();
    Vec3d                  dir   = Vec3d::Zero();
    FrameKind              frame = FrameKind::World;
    int                    facet = -1;
    int                    part  = -1; // a facet seed's part, -1 when not given
    Vec2d                  pixel = Vec2d::Zero();
    nlohmann::json         camera; // a pixel seed's camera, null when not given
    std::optional<SeedHit> hit;
};

struct SelectorSpec
{
    enum class Kind {
        All, Facets, Normal, Overhang, ZRange, Slab, HalfSpace, Box, OrientedBox, Sphere, Cylinder, Capsule, Stroke,
        Connected, SameState, And, Or, Not
    };
    Kind                      kind = Kind::All;
    std::string               path;
    FrameKind                 frame = FrameKind::World;
    std::vector<int>          ids;       // facets
    int                       part = -1; // facets: of this part only
    Vec3d                     a = Vec3d::Zero(), b = Vec3d::Zero();
    Matrix3d                  rotation = Matrix3d::Identity();
    double                    x = 0., y = 0.;
    bool                      flag = true;
    std::vector<SeedSpec>     seeds;
    std::vector<SelectorSpec> children;
};

// The selector `value`, checked. Throws ToolFailure (invalid_argument) naming the member at fault
// ("selector.and[1].box.min") and what it takes.
SelectorSpec parse_selector(const nlohmann::json& value, const std::string& path = "selector");

// The ray through a pixel seed's pixel, origin and unit direction in the world frame: `camera` is the seed's camera
// (null when it gives none) and `path` the seed's, for messages. Throws ToolFailure.
using PixelRay = std::function<std::pair<Vec3d, Vec3d>(const Vec2d& pixel, const nlohmann::json& camera, const std::string& path)>;

// The ray through `pixel` of a camera given as its matrices: view_matrix and projection_matrix (4x4, row-major, as
// rows or 16 numbers) and the picture's width and height in pixels, u right and v down from the top-left corner.
// Throws ToolFailure (invalid_argument) for another camera or a pixel outside the picture.
std::pair<Vec3d, Vec3d> matrix_camera_ray(const nlohmann::json& camera, const Vec2d& pixel, const std::string& path);

// Places every seed of `spec` on the targets: the closest surface point, the first hit of a ray, a facet's centroid.
// Throws ToolFailure: seed_missed for a ray that hits no target, invalid_argument for a facet seed or a facets selector
// that names a part that is not painted or a facet it does not have.
void resolve_seeds(SelectorSpec& spec, const std::vector<PaintTarget>& targets, const PixelRay& pixel_ray);

// The seeds and where they landed, for the reply: [{path, type, part, facet, point, normal, snap_distance_mm}].
nlohmann::json seeds_json(const SelectorSpec& spec, const std::vector<PaintTarget>& targets);

bool has_seeds(const SelectorSpec& spec);

// The FacetPaint selector for target `target`: a seed that landed on another part selects nothing here.
FacetPaint::Selector compile(const SelectorSpec& spec, const std::vector<PaintTarget>& targets, std::size_t target);

}}}} // namespace Slic3r::GUI::Mcp::Paint
