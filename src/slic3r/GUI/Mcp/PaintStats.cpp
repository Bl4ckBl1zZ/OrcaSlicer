#include "PaintStats.hpp"

#include "slic3r/GUI/CommandTypes.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp { namespace Paint {

using nlohmann::json;

namespace {

// Adding 0 turns a rounded -0 into 0.
double r3(double v) { return std::round(v * 1e3) / 1e3 + 0.; }
double r6(double v) { return std::round(v * 1e6) / 1e6 + 0.; }

json vec_json(const Vec3d& v) { return {r3(v.x()), r3(v.y()), r3(v.z())}; }

const std::pair<const char*, FacetPaint::Channel> kChannels[] = {{"supports", FacetPaint::Channel::Support},
                                                                  {"seam", FacetPaint::Channel::Seam},
                                                                  {"color", FacetPaint::Channel::Color},
                                                                  {"fuzzy_skin", FacetPaint::Channel::FuzzySkin}};

} // namespace

json box_json(const BoundingBoxf3& box)
{
    if (!box.defined)
        return nullptr;
    return {{"min", vec_json(box.min)}, {"max", vec_json(box.max)}};
}

FacetPaint::Channel channel_of(const std::string& type)
{
    for (const auto& [name, channel] : kChannels)
        if (type == name)
            return channel;
    throw ToolFailure("type must be supports, seam, color or fuzzy_skin", {{"code", "invalid_argument"}});
}

const char* channel_type(FacetPaint::Channel channel)
{
    for (const auto& [name, c] : kChannels)
        if (c == channel)
            return name;
    return "supports";
}

std::string state_name(FacetPaint::Channel channel, EnforcerBlockerType state)
{
    if (state == EnforcerBlockerType::NONE)
        return "none";
    switch (channel) {
    case FacetPaint::Channel::Support:
    case FacetPaint::Channel::Seam:
        if (state == EnforcerBlockerType::ENFORCER)
            return "enforce";
        if (state == EnforcerBlockerType::BLOCKER)
            return "block";
        break;
    case FacetPaint::Channel::FuzzySkin:
        if (state == EnforcerBlockerType::FUZZY_SKIN)
            return "fuzzy";
        break;
    case FacetPaint::Channel::Color: return "filament_" + std::to_string(int(state));
    }
    return "state_" + std::to_string(int(state));
}

EnforcerBlockerType parse_state(FacetPaint::Channel channel, const json& value, const char* what, int filaments)
{
    const std::string name = value.is_string() ? value.get<std::string>() : std::string();
    if (name == "none")
        return EnforcerBlockerType::NONE;
    if (channel == FacetPaint::Channel::Color && name.rfind("filament_", 0) == 0 && name.size() > 9 && name.size() < 12 &&
        std::all_of(name.begin() + 9, name.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        const int slot = std::stoi(name.substr(9));
        if (slot < 1 || slot > int(EnforcerBlockerType::ExtruderMax))
            throw ToolFailure(std::string(what) + " " + name + " is no filament slot: color paints slots 1 to " +
                                  std::to_string(int(EnforcerBlockerType::ExtruderMax)),
                              {{"code", "invalid_argument"}});
        if (slot > filaments)
            throw ToolFailure(std::string(what) + " " + name + " names filament slot " + std::to_string(slot) + ", and the project has " +
                                  std::to_string(filaments),
                              {{"code", "invalid_argument"},
                               {"filaments", filaments},
                               {"hint", "Add the slot with filament_add first; filament_list lists the slots."}});
        return EnforcerBlockerType(slot);
    }
    if ((channel == FacetPaint::Channel::Support || channel == FacetPaint::Channel::Seam) && (name == "enforce" || name == "block"))
        return name == "enforce" ? EnforcerBlockerType::ENFORCER : EnforcerBlockerType::BLOCKER;
    if (channel == FacetPaint::Channel::FuzzySkin && name == "fuzzy")
        return EnforcerBlockerType::FUZZY_SKIN;
    const char* takes = channel == FacetPaint::Channel::Color     ? "filament_<n> (a filament slot, from 1) or none" :
                        channel == FacetPaint::Channel::FuzzySkin ? "fuzzy or none" :
                                                                    "enforce, block or none";
    throw ToolFailure(std::string(what) + " " + value.dump() + " is no state of type " + channel_type(channel) + ", which takes " + takes,
                      {{"code", "invalid_argument"}});
}

json states_json(FacetPaint::Channel channel, const FacetPaint::Stats& stats)
{
    json out = json::object();
    for (const FacetPaint::StateStats& s : stats.states)
        out[state_name(channel, s.state)] = {{"area_mm2", r3(s.area)},
                                             {"fraction", r6(s.fraction)},
                                             {"triangles", s.triangles},
                                             {"box", box_json(s.bbox_world)},
                                             {"box_object", box_json(s.bbox_object)}};
    return out;
}

namespace {

struct Leaf
{
    Vec3f               a, b, c;
    EnforcerBlockerType state;
    int                 facet;
};

std::vector<Leaf> painted_leaves(const PaintTarget& target, FacetPaint::Channel channel)
{
    std::vector<Leaf>       leaves;
    const FacetsAnnotation& annotation = FacetPaint::annotation(*target.volume, channel);
    if (annotation.empty())
        return leaves;
    TriangleSelector selector(target.volume->mesh());
    selector.deserialize(annotation.get_data(), false, FacetPaint::max_state(channel));
    selector.for_each_leaf([&leaves](const Vec3f& a, const Vec3f& b, const Vec3f& c, EnforcerBlockerType state, int facet) {
        if (state != EnforcerBlockerType::NONE)
            leaves.push_back({a, b, c, state, facet});
    });
    return leaves;
}

// A vertex by its bits: split children share their corners exactly, and neighbouring facets the mesh's vertices.
struct VertexKey
{
    float x, y, z;
    bool  operator==(const VertexKey& o) const { return std::memcmp(this, &o, sizeof(VertexKey)) == 0; }
};
struct VertexHash
{
    std::size_t operator()(const VertexKey& k) const
    {
        std::uint32_t v[3];
        std::memcpy(v, &k, sizeof(v));
        std::size_t h = v[0];
        h             = h * 1000003u ^ v[1];
        h             = h * 1000003u ^ v[2];
        return h;
    }
};

std::size_t find_root(std::vector<std::size_t>& parent, std::size_t i)
{
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i         = parent[i];
    }
    return i;
}

} // namespace

json regions_json(const PaintTarget& target, FacetPaint::Channel channel, std::size_t limit, std::size_t& total)
{
    total                         = 0;
    const std::vector<Leaf> leaves = painted_leaves(target, channel);
    json                    out    = json::array();
    if (leaves.empty())
        return out;

    // Leaves of one state that share a corner are one region.
    std::vector<std::size_t> parent(leaves.size());
    std::iota(parent.begin(), parent.end(), std::size_t(0));
    const auto join = [&parent](std::size_t a, std::size_t b) {
        const std::size_t ra = find_root(parent, a), rb = find_root(parent, b);
        if (ra != rb)
            parent[ra] = rb;
    };
    std::map<EnforcerBlockerType, std::unordered_map<VertexKey, std::size_t, VertexHash>> by_state;
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        auto& corners = by_state[leaves[i].state];
        for (const Vec3f* p : {&leaves[i].a, &leaves[i].b, &leaves[i].c}) {
            const auto [it, inserted] = corners.emplace(VertexKey{p->x(), p->y(), p->z()}, i);
            if (!inserted)
                join(i, it->second);
        }
    }
    // A leaf beside a finer-split neighbour shares only an edge with the leaves along it, whose corners on it are its
    // midpoints (TriangleSelector splits at 0.5f * (a + b)): follow the midpoints of every edge.
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        const auto&                                          corners = by_state[leaves[i].state];
        std::function<void(const Vec3f&, const Vec3f&, int)> follow  = [&](const Vec3f& p, const Vec3f& q, int depth) {
            const Vec3f m  = 0.5f * (p + q);
            const auto  it = corners.find(VertexKey{m.x(), m.y(), m.z()});
            if (it == corners.end())
                return;
            join(i, it->second);
            if (depth < 20) {
                follow(p, m, depth + 1);
                follow(m, q, depth + 1);
            }
        };
        follow(leaves[i].a, leaves[i].b, 0);
        follow(leaves[i].b, leaves[i].c, 0);
        follow(leaves[i].c, leaves[i].a, 0);
    }

    const Transform3d world  = target.world_from_mesh();
    const Transform3d object = target.volume->get_matrix();
    struct Region
    {
        EnforcerBlockerType state = EnforcerBlockerType::NONE;
        double              area  = 0.;
        std::size_t         triangles = 0;
        BoundingBoxf3       box, box_object;
        Vec3d               centroid = Vec3d::Zero();
        Vec3d               normal   = Vec3d::Zero();
    };
    std::unordered_map<std::size_t, Region> regions;
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        Region&      r = regions[find_root(parent, i)];
        const Leaf&  l = leaves[i];
        const Vec3d  a = world * l.a.cast<double>(), b = world * l.b.cast<double>(), c = world * l.c.cast<double>();
        const Vec3d  cross = (b - a).cross(c - a);
        const double area  = 0.5 * cross.norm();
        r.state = l.state;
        r.area += area;
        ++r.triangles;
        r.centroid += area * (a + b + c) / 3.;
        r.normal += 0.5 * cross; // weighted by area
        for (const Vec3d& p : {a, b, c})
            r.box.merge(p);
        for (const Vec3f* p : {&l.a, &l.b, &l.c})
            r.box_object.merge(Vec3d(object * p->cast<double>()));
    }
    std::vector<const Region*> sorted;
    for (const auto& [root, region] : regions)
        sorted.push_back(&region);
    std::sort(sorted.begin(), sorted.end(), [](const Region* x, const Region* y) { return x->area > y->area; });
    total = sorted.size();
    for (std::size_t i = 0; i < sorted.size() && i < limit; ++i) {
        const Region& r = *sorted[i];
        const double  n = r.normal.norm();
        out.push_back({{"state", state_name(channel, r.state)},
                       {"area_mm2", r3(r.area)},
                       {"triangles", r.triangles},
                       {"box", box_json(r.box)},
                       {"box_object", box_json(r.box_object)},
                       {"centroid", vec_json(r.area > 0. ? Vec3d(r.centroid / r.area) : Vec3d(r.box.center()))},
                       {"mean_normal", n > 1e-12 ? vec_json(r.normal / n) : json(nullptr)},
                       // How flat the region is: its summed area vectors over its area, 1 for a plane and near 0 for a
                       // closed shell.
                       {"flatness", r.area > 0. ? r3(n / r.area) : 0.}});
    }
    return out;
}

json facets_json(const PaintTarget& target, FacetPaint::Channel channel, std::size_t limit)
{
    std::map<EnforcerBlockerType, std::set<int>> per_state;
    for (const Leaf& l : painted_leaves(target, channel))
        per_state[l.state].insert(l.facet);
    json out = json::object();
    for (const auto& [state, ids] : per_state) {
        json list = json::array();
        for (int id : ids) {
            if (list.size() >= limit)
                break;
            list.push_back(id);
        }
        out[state_name(channel, state)] = {{"count", ids.size()}, {"ids", std::move(list)}, {"truncated", ids.size() > limit}};
    }
    return out;
}

}}}} // namespace Slic3r::GUI::Mcp::Paint
