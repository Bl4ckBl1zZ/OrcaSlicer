#include "slic3r/GUI/Mcp/MeshGeometry.hpp"

#include "libslic3r/libslic3r.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp { namespace MeshGeometry {

namespace {

// Union-find over facet indices.
struct Groups
{
    explicit Groups(std::size_t count) : parent(count) { std::iota(parent.begin(), parent.end(), std::size_t(0)); }

    std::size_t find(std::size_t i)
    {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i         = parent[i];
        }
        return i;
    }

    void join(std::size_t a, std::size_t b)
    {
        a = find(a);
        b = find(b);
        if (a != b)
            parent[b] = a;
    }

    std::vector<std::size_t> parent;
};

Vec3d vertex(const indexed_triangle_set& its, int index) { return its.vertices[std::size_t(index)].cast<double>(); }

} // namespace

RayHit ray_mesh(const indexed_triangle_set& its, const Transform3d& world, const Vec3d& origin, const Vec3d& direction)
{
    // In the mesh's own frame. The direction is not normalised there, so the ray's parameter is the same in both frames.
    const Transform3d inverse = world.inverse();
    const Vec3d       o       = inverse * origin;
    const Vec3d       d       = inverse.linear() * direction;

    RayHit hit;
    double nearest = std::numeric_limits<double>::max();
    Vec3d  normal  = Vec3d::Zero();
    for (std::size_t f = 0; f < its.indices.size(); ++f) {
        const Vec3d a = vertex(its, its.indices[f][0]);
        const Vec3d b = vertex(its, its.indices[f][1]);
        const Vec3d c = vertex(its, its.indices[f][2]);
        // Moeller-Trumbore.
        const Vec3d  e1  = b - a;
        const Vec3d  e2  = c - a;
        const Vec3d  p   = d.cross(e2);
        const double det = e1.dot(p);
        if (std::abs(det) < 1e-12)
            continue;
        const double inv = 1. / det;
        const Vec3d  s   = o - a;
        const double u   = s.dot(p) * inv;
        if (u < -1e-9 || u > 1. + 1e-9)
            continue;
        const Vec3d  q = s.cross(e1);
        const double v = d.dot(q) * inv;
        if (v < -1e-9 || u + v > 1. + 1e-9)
            continue;
        const double t = e2.dot(q) * inv;
        if (t <= 1e-9 || t >= nearest)
            continue;
        nearest   = t;
        hit.hit   = true;
        hit.facet = int(f);
        normal    = e1.cross(e2);
    }
    if (hit.hit) {
        hit.distance = nearest * direction.norm();
        hit.point    = origin + nearest * direction;
        // Normals transform with the inverse transpose, which keeps an outward normal outward under a mirroring placement.
        const Eigen::Matrix3d linear = world.linear();
        hit.normal                   = (linear.inverse().transpose() * normal).normalized();
    }
    return hit;
}

double surface_area(const indexed_triangle_set& its, const Transform3d& world)
{
    double area = 0.;
    for (const auto& facet : its.indices) {
        const Vec3d a = world * vertex(its, facet[0]);
        const Vec3d b = world * vertex(its, facet[1]);
        const Vec3d c = world * vertex(its, facet[2]);
        area += 0.5 * (b - a).cross(c - a).norm();
    }
    return area;
}

OverhangReport overhangs(const indexed_triangle_set& its, const Transform3d& world, double threshold_deg, double bed_z)
{
    OverhangReport report;
    report.lowest_z    = std::numeric_limits<double>::max();
    const double limit = std::cos(std::clamp(threshold_deg, 0., 90.) * PI / 180.);

    std::vector<Vec3d> vertices;
    vertices.reserve(its.vertices.size());
    for (const auto& v : its.vertices)
        vertices.push_back(world * v.cast<double>());
    // A mirroring placement reverses the winding, and with it the computed normals.
    const double winding = world.linear().determinant() < 0. ? -1. : 1.;

    std::vector<char>   overhanging(its.indices.size(), 0);
    std::vector<double> areas(its.indices.size(), 0.);
    for (std::size_t f = 0; f < its.indices.size(); ++f) {
        const Vec3d& a          = vertices[std::size_t(its.indices[f][0])];
        const Vec3d& b          = vertices[std::size_t(its.indices[f][1])];
        const Vec3d& c          = vertices[std::size_t(its.indices[f][2])];
        const Vec3d  cross      = winding * (b - a).cross(c - a);
        const double twice_area = cross.norm();
        if (twice_area < 1e-12 || -cross.z() / twice_area <= limit)
            continue;
        if (a.z() < bed_z + 0.05 && b.z() < bed_z + 0.05 && c.z() < bed_z + 0.05)
            continue; // resting on the bed
        overhanging[f] = 1;
        areas[f]       = 0.5 * twice_area;
    }

    // Overhanging facets that share a vertex are one cluster.
    constexpr std::size_t    none = std::numeric_limits<std::size_t>::max();
    Groups                   groups(its.indices.size());
    std::vector<std::size_t> first_facet(its.vertices.size(), none);
    for (std::size_t f = 0; f < its.indices.size(); ++f)
        if (overhanging[f])
            for (int k = 0; k < 3; ++k) {
                std::size_t& first = first_facet[std::size_t(its.indices[f][k])];
                if (first == none)
                    first = f;
                else
                    groups.join(first, f);
            }
    std::vector<std::size_t> cluster_of(its.indices.size(), none);
    for (std::size_t f = 0; f < its.indices.size(); ++f) {
        if (!overhanging[f])
            continue;
        const std::size_t root = groups.find(f);
        if (cluster_of[root] == none) {
            cluster_of[root] = report.clusters.size();
            report.clusters.emplace_back();
        }
        OverhangCluster& cluster = report.clusters[cluster_of[root]];
        cluster.area += areas[f];
        ++cluster.facets;
        for (int k = 0; k < 3; ++k) {
            const Vec3d& v = vertices[std::size_t(its.indices[f][k])];
            cluster.box.merge(v);
            report.lowest_z = std::min(report.lowest_z, v.z());
        }
        report.area += areas[f];
        ++report.facets;
    }
    std::sort(report.clusters.begin(), report.clusters.end(),
              [](const OverhangCluster& a, const OverhangCluster& b) { return a.area > b.area; });
    if (report.facets == 0)
        report.lowest_z = 0.;
    return report;
}

std::vector<FlatFace> flat_faces(const TriangleMesh& mesh, double min_area_ratio, std::size_t max_faces)
{
    std::vector<FlatFace> faces;
    if (mesh.empty())
        return faces;
    const TriangleMesh          hull = mesh.convex_hull_3d();
    const indexed_triangle_set& its  = hull.its;
    // The hull's triangles that lie in one plane, their normals within about a degree, are one face.
    for (const auto& facet : its.indices) {
        const Vec3d  a          = vertex(its, facet[0]);
        const Vec3d  cross      = (vertex(its, facet[1]) - a).cross(vertex(its, facet[2]) - a);
        const double twice_area = cross.norm();
        if (twice_area < 1e-9)
            continue;
        const Vec3d normal = cross / twice_area;
        const auto  same   = std::find_if(faces.begin(), faces.end(), [&normal](const FlatFace& face) { return face.normal.dot(normal) > 0.9998; });
        if (same != faces.end())
            same->area += 0.5 * twice_area;
        else
            faces.push_back(FlatFace{normal, 0.5 * twice_area});
    }
    std::sort(faces.begin(), faces.end(), [](const FlatFace& a, const FlatFace& b) { return a.area > b.area; });
    if (!faces.empty()) {
        const double smallest = faces.front().area * min_area_ratio;
        faces.erase(std::remove_if(faces.begin(), faces.end(), [smallest](const FlatFace& face) { return face.area < smallest; }),
                    faces.end());
    }
    if (faces.size() > max_faces)
        faces.resize(max_faces);
    return faces;
}

FreeSpotPlacer::FreeSpotPlacer(double spacing, const BoundingBoxf& bed, std::vector<BoundingBoxf> on_bed,
                               std::vector<BoundingBoxf> everywhere, const Vec2d& park_origin, double park_width)
    : m_spacing(std::max(0., spacing))
    , m_bed(bed)
    , m_on_bed(std::move(on_bed))
    , m_everywhere(std::move(everywhere))
    , m_park_origin(park_origin)
    , m_park_width(park_width)
{}

bool FreeSpotPlacer::clear_of(const BoundingBoxf& cell, const std::vector<BoundingBoxf>& boxes) const
{
    const double gap = m_spacing - 1e-6;
    for (const BoundingBoxf& b : boxes)
        if (cell.min.x() < b.max.x() + gap && b.min.x() - gap < cell.max.x() && cell.min.y() < b.max.y() + gap &&
            b.min.y() - gap < cell.max.y())
            return false;
    return true;
}

FreeSpotPlacer::Spot FreeSpotPlacer::place(const BoundingBoxf& source)
{
    const Vec2d  size   = source.size();
    const double step_x = size.x() + m_spacing;
    const double step_y = size.y() + m_spacing;
    const double eps    = 1e-6;
    if (m_bed.defined && step_x > 0. && step_y > 0.) {
        // The cells that fit on the bed, by their offset in steps from the source.
        const int i_lo = int(std::ceil((m_bed.min.x() - source.min.x()) / step_x - eps));
        const int i_hi = int(std::floor((m_bed.max.x() - size.x() - source.min.x()) / step_x + eps));
        const int j_lo = int(std::ceil((m_bed.min.y() - source.min.y()) / step_y - eps));
        const int j_hi = int(std::floor((m_bed.max.y() - size.y() - source.min.y()) / step_y + eps));
        struct Cell
        {
            double distance;
            int    j, i;
        };
        std::vector<Cell> cells;
        for (int j = j_lo; j <= j_hi; ++j)
            for (int i = i_lo; i <= i_hi; ++i)
                cells.push_back({std::hypot(i * step_x, j * step_y), j, i});
        // Nearest first; at equal distance the source's row, then the row behind it, then right before left.
        std::sort(cells.begin(), cells.end(), [](const Cell& a, const Cell& b) {
            if (std::abs(a.distance - b.distance) > 1e-6)
                return a.distance < b.distance;
            if (std::abs(a.j) != std::abs(b.j))
                return std::abs(a.j) < std::abs(b.j);
            if (a.j != b.j)
                return a.j > b.j;
            return a.i > b.i;
        });
        for (const Cell& c : cells) {
            const Vec2d        min = source.min + Vec2d(c.i * step_x, c.j * step_y);
            const BoundingBoxf cell(min, min + size);
            if (clear_of(cell, m_on_bed) && clear_of(cell, m_placed)) {
                m_placed.push_back(cell);
                return {min, true};
            }
        }
    }
    const int per_row = std::max(1, int((m_park_width + m_spacing) / std::max(step_x, eps)));
    for (int k = 0;; ++k) {
        const Vec2d        min = m_park_origin + Vec2d((k % per_row) * step_x, (k / per_row) * step_y);
        const BoundingBoxf cell(min, min + size);
        if (clear_of(cell, m_everywhere) && clear_of(cell, m_placed)) {
            m_placed.push_back(cell);
            return {min, false};
        }
    }
}

}}}} // namespace Slic3r::GUI::Mcp::MeshGeometry
