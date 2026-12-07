#pragma once

// Geometry the object commands compute on meshes and boxes: what a ray hits, surface area, overhangs, the flat faces an
// object can be laid on, and free spots on a bed for copies. Plain libslic3r data in and out, no GUI, so they are tested
// without the app (tests/slic3rutils/test_mcp_mesh_geometry.cpp).

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <cstddef>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp { namespace MeshGeometry {

struct RayHit
{
    bool   hit      = false;
    double distance = 0.;                // along the ray, in mm when `direction` has unit length
    int    facet    = -1;                // index into its.indices
    Vec3d  point    = Vec3d::Zero();     // world
    Vec3d  normal   = Vec3d::Zero();     // world, unit length, the facet's outward normal as the mesh winds it
};

// The nearest point where the ray (world coordinates) meets the mesh placed by `world`.
RayHit ray_mesh(const indexed_triangle_set& its, const Transform3d& world, const Vec3d& origin, const Vec3d& direction);

// The surface area of the mesh placed by `world`, mm2.
double surface_area(const indexed_triangle_set& its, const Transform3d& world);

struct OverhangCluster
{
    BoundingBoxf3 box; // world
    double        area   = 0.;
    std::size_t   facets = 0;
};

struct OverhangReport
{
    double                       area     = 0.;
    std::size_t                  facets   = 0;
    double                       lowest_z = 0.; // the lowest point of an overhanging facet, world; 0 with none
    std::vector<OverhangCluster> clusters;      // overhanging facets that share a vertex, largest first
};

// The facets whose normal is within `threshold_deg` of straight down, the test the support painting gizmo's "highlight
// overhangs by angle" applies. A facet resting on the bed (every vertex within 0.05 mm of `bed_z`) is none.
OverhangReport overhangs(const indexed_triangle_set& its, const Transform3d& world, double threshold_deg, double bed_z);

struct FlatFace
{
    Vec3d  normal = Vec3d::Zero(); // outward, unit length, in the frame of the mesh given
    double area   = 0.;
};

// The planes of the mesh's convex hull, largest first: the faces it can be laid on, as the Lay on Face gizmo offers
// them. A face under `min_area_ratio` of the largest is left out, and at most `max_faces` are kept.
std::vector<FlatFace> flat_faces(const TriangleMesh& mesh, double min_area_ratio = 0.02, std::size_t max_faces = 20);

// Where copies of an object go when they are spread out instead of stacked on the source: the free cell nearest to the
// source on a grid laid from it across the bed, cells a box size plus `spacing` apart, clear by `spacing` of what stands
// on the bed and of the copies placed before. With no such cell (or no bed), a row parked beside the beds, from
// `park_origin` towards +X, `park_width` wide, then row after row towards +Y, clear of everything.
class FreeSpotPlacer
{
public:
    struct Spot
    {
        Vec2d min    = Vec2d::Zero(); // the copy's box's min corner
        bool  on_bed = false;
    };

    FreeSpotPlacer(double spacing, const BoundingBoxf& bed, std::vector<BoundingBoxf> on_bed, std::vector<BoundingBoxf> everywhere,
                   const Vec2d& park_origin, double park_width);

    // The spot for a copy of `source` (XY box), which the copies placed after it keep clear of.
    Spot place(const BoundingBoxf& source);

private:
    bool clear_of(const BoundingBoxf& cell, const std::vector<BoundingBoxf>& boxes) const;

    double                    m_spacing;
    BoundingBoxf              m_bed;
    std::vector<BoundingBoxf> m_on_bed;
    std::vector<BoundingBoxf> m_everywhere;
    std::vector<BoundingBoxf> m_placed;
    Vec2d                     m_park_origin;
    double                    m_park_width;
};

}}}} // namespace Slic3r::GUI::Mcp::MeshGeometry
