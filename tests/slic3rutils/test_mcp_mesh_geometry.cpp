// The geometry object_mesh_describe, object_lay_on_face {auto} and the copies' placement compute (MeshGeometry.hpp):
// rays, areas, overhangs, flat faces and free spots, on cubes whose answers are known.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "slic3r/GUI/Mcp/MeshGeometry.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <cmath>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI::Mcp::MeshGeometry;
using Catch::Matchers::WithinAbs;

TEST_CASE("a ray meets a cube's near face with its outward normal", "[Mcp][MeshGeometry]")
{
    const indexed_triangle_set cube  = its_make_cube(10., 10., 10.);
    const Transform3d          world = Geometry::translation_transform(Vec3d(100., 100., 0.));

    // Straight down onto the top face.
    const RayHit top = ray_mesh(cube, world, Vec3d(105., 105., 50.), Vec3d(0., 0., -1.));
    REQUIRE(top.hit);
    CHECK_THAT(top.distance, WithinAbs(40., 1e-6));
    CHECK_THAT(top.point.z(), WithinAbs(10., 1e-6));
    CHECK_THAT(top.normal.z(), WithinAbs(1., 1e-6));

    // From -X onto the left face, through a mirroring placement, whose normal still points out.
    const Transform3d mirrored = world * Geometry::scale_transform(Vec3d(-1., 1., 1.));
    const RayHit      side     = ray_mesh(cube, mirrored, Vec3d(0., 105., 5.), Vec3d(1., 0., 0.));
    REQUIRE(side.hit);
    CHECK_THAT(side.point.x(), WithinAbs(90., 1e-6));
    CHECK_THAT(side.normal.x(), WithinAbs(-1., 1e-6));

    CHECK_FALSE(ray_mesh(cube, world, Vec3d(0., 0., 50.), Vec3d(0., 0., -1.)).hit);
}

TEST_CASE("a cube's surface area scales with its placement", "[Mcp][MeshGeometry]")
{
    const indexed_triangle_set cube = its_make_cube(10., 10., 10.);
    CHECK_THAT(surface_area(cube, Transform3d::Identity()), WithinAbs(600., 1e-6));
    CHECK_THAT(surface_area(cube, Geometry::scale_transform(Vec3d(2., 2., 2.))), WithinAbs(2400., 1e-6));
}

TEST_CASE("a cube's bottom overhangs only when it is off the bed", "[Mcp][MeshGeometry]")
{
    const indexed_triangle_set cube = its_make_cube(10., 10., 10.);

    // On the bed: its bottom rests there.
    const OverhangReport resting = overhangs(cube, Transform3d::Identity(), 45., 0.);
    CHECK(resting.facets == 0);
    CHECK(resting.clusters.empty());

    // Lifted by 5 mm over a bed at 0: the bottom face is one cluster of 100 mm2.
    const OverhangReport lifted = overhangs(cube, Geometry::translation_transform(Vec3d(0., 0., 5.)), 45., 0.);
    CHECK(lifted.facets == 2);
    CHECK_THAT(lifted.area, WithinAbs(100., 1e-6));
    REQUIRE(lifted.clusters.size() == 1);
    CHECK_THAT(lifted.lowest_z, WithinAbs(5., 1e-6));
    CHECK_THAT(lifted.clusters.front().box.max.z(), WithinAbs(5., 1e-6));

    // Mirrored, the bottom is still the face that points down.
    const OverhangReport mirrored =
        overhangs(cube, Geometry::translation_transform(Vec3d(0., 0., 5.)) * Geometry::scale_transform(Vec3d(-1., 1., 1.)), 45., 0.);
    CHECK(mirrored.facets == 2);
}

TEST_CASE("a box's flat faces are its six sides, largest first", "[Mcp][MeshGeometry]")
{
    const TriangleMesh           box(its_make_cube(20., 10., 5.));
    const std::vector<FlatFace> faces = flat_faces(box);
    REQUIRE(faces.size() == 6);
    // The two 20 x 10 faces first, top and bottom.
    CHECK_THAT(faces[0].area, WithinAbs(200., 1e-6));
    CHECK_THAT(faces[1].area, WithinAbs(200., 1e-6));
    CHECK_THAT(std::abs(faces[0].normal.z()), WithinAbs(1., 1e-6));
    CHECK_THAT(faces[5].area, WithinAbs(50., 1e-6));
    // A ratio above the smallest's share leaves it out, and max_faces keeps the first ones.
    CHECK(flat_faces(box, 0.3).size() == 4);
    CHECK(flat_faces(box, 0.02, 2).size() == 2);
    CHECK(flat_faces(TriangleMesh()).empty());
}

TEST_CASE("free spots go beside the source on the bed, then to a parked row", "[Mcp][MeshGeometry]")
{
    const BoundingBoxf bed(Vec2d(0., 0.), Vec2d(100., 100.));
    const BoundingBoxf source(Vec2d(40., 40.), Vec2d(60., 60.));
    FreeSpotPlacer     placer(5., bed, {source}, {source}, Vec2d(0., 110.), 100.);

    // The nearest cells are one step (25 mm) away along an axis; the source's row first, the right before the left.
    const FreeSpotPlacer::Spot first = placer.place(source);
    CHECK(first.on_bed);
    CHECK_THAT(first.min.x(), WithinAbs(65., 1e-9));
    CHECK_THAT(first.min.y(), WithinAbs(40., 1e-9));
    const FreeSpotPlacer::Spot second = placer.place(source);
    CHECK(second.on_bed);
    CHECK_THAT(second.min.x(), WithinAbs(15., 1e-9));
    CHECK_THAT(second.min.y(), WithinAbs(40., 1e-9));

    // The bed holds 3 x 3 cells, the source in the middle one: 8 copies beside it, the 9th is parked.
    FreeSpotPlacer filling(5., bed, {source}, {source}, Vec2d(0., 110.), 100.);
    int            on_bed = 0;
    for (int k = 0; k < 8; ++k)
        on_bed += filling.place(source).on_bed ? 1 : 0;
    CHECK(on_bed == 8);
    const FreeSpotPlacer::Spot parked = filling.place(source);
    CHECK_FALSE(parked.on_bed);
    CHECK_THAT(parked.min.y(), WithinAbs(110., 1e-9));

    // With no bed every copy is parked, in rows, each clear of the last.
    FreeSpotPlacer             nowhere(5., BoundingBoxf(), {}, {}, Vec2d(0., 110.), 50.);
    const FreeSpotPlacer::Spot a = nowhere.place(source);
    const FreeSpotPlacer::Spot b = nowhere.place(source);
    const FreeSpotPlacer::Spot c = nowhere.place(source);
    CHECK_FALSE(a.on_bed);
    CHECK_THAT(b.min.x() - a.min.x(), WithinAbs(25., 1e-9));
    CHECK_THAT(c.min.x(), WithinAbs(0., 1e-9));
    CHECK_THAT(c.min.y() - a.min.y(), WithinAbs(25., 1e-9));
}
