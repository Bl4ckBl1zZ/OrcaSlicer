#include "PreviewRenderer.hpp"

#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/LibVGCode/LibVGCodeWrapper.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libvgcode/include/ColorRange.hpp"
#include "libvgcode/include/GCodeInputData.hpp"
#include "libvgcode/include/PathVertex.hpp"
#include "libvgcode/include/Types.hpp"
#include "libvgcode/include/Viewer.hpp"

#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::string hex(const libvgcode::Color& c)
{
    char text[8];
    std::snprintf(text, sizeof(text), "#%02X%02X%02X", unsigned(c[0]), unsigned(c[1]), unsigned(c[2]));
    return text;
}

// A legend key in any case, with _ or a space between words, as view_set's legend reads it.
bool same_legend_key(const std::string& given, const std::string& name)
{
    const auto fold = [](char c) { return c == '_' ? ' ' : char(std::tolower(static_cast<unsigned char>(c))); };
    return given.size() == name.size() && std::equal(given.begin(), given.end(), name.begin(), [&fold](char a, char b) { return fold(a) == fold(b); });
}

// Each named legend row shown or hidden. A row any print has but this one lacks shows nothing, so it is ignored.
void apply_legend(libvgcode::Viewer& viewer, const json& legend)
{
    if (!legend.is_object())
        throw ToolFailure("legend must be an object of row names and true (show) or false (hide)");
    for (auto item = legend.begin(); item != legend.end(); ++item) {
        const std::string& key = item.key();
        if (!item.value().is_boolean())
            throw ToolFailure("legend \"" + key + "\" must be true (show) or false (hide)");
        const bool show  = item.value().get<bool>();
        bool       known = false;
        for (std::size_t r = 0; r < libvgcode::GCODE_EXTRUSION_ROLES_COUNT; ++r) {
            const auto role = libvgcode::EGCodeExtrusionRole(r);
            if (!same_legend_key(key, legend_feature_key(role)))
                continue;
            known = true;
            if (viewer.is_extrusion_role_visible(role) != show)
                viewer.toggle_extrusion_role_visibility(role);
        }
        for (std::size_t o = 0; o < libvgcode::OPTION_TYPES_COUNT; ++o) {
            const auto  option = libvgcode::EOptionType(o);
            const char* name   = legend_option_key(option);
            if (name == nullptr || !same_legend_key(key, name))
                continue;
            known = true;
            if (viewer.is_option_visible(option) != show)
                viewer.toggle_option_visibility(option);
        }
        if (!known)
            throw ToolFailure("Unknown legend item \"" + key + "\"; the rows are feature types as plate_slice_stats names them, "
                              "travel, wipe, retract, unretract, seams, filament_changes, color_changes, pauses and custom_gcode");
    }
}

} // namespace

const GCodeProcessorResult& preview_result(Plater& plater, int plate)
{
    if (plater.printer_technology() != ptFFF)
        throw ToolFailure("The Preview needs an FFF printer");
    // The background process may be rewriting a result whatever its valid flag says.
    if (plater.is_slicing_any())
        throw ToolFailure("Slicing is in progress; app_wait {\"for\": \"idle\"} first");
    PartPlate*                  part_plate = plater.get_partplate_list().get_plate(plate);
    const GCodeProcessorResult* result     = part_plate != nullptr ? part_plate->get_slice_result() : nullptr;
    const std::string           name       = "Plate " + std::to_string(plate);
    const std::string           slice_it   = "plate_slice {\"plates\": " + std::to_string(plate) + "}";
    if (result == nullptr || !part_plate->is_slice_result_valid())
        throw ToolFailure(name + " has no up-to-date slice; " + slice_it + " first");
    // Of a project opened from a sliced 3MF, a plate the Preview has not shown keeps only the file's totals.
    if (result->moves.empty())
        throw ToolFailure(name + " has no toolpaths, only the totals of a sliced 3MF; " + slice_it + " again for layer data");
    return *result;
}

void PreviewPass::ViewerDeleter::operator()(libvgcode::Viewer* viewer) const
{
    viewer->shutdown();
    delete viewer;
}

PreviewPass::PreviewPass(Plater& plater, const GCodeProcessorResult& result, const PreviewOptions& options)
{
    libvgcode::EViewType view_type = libvgcode::EViewType::FeatureType;
    if (!options.view_type.empty() && !GCodeViewer::view_type_from_config_name(options.view_type, view_type))
        throw ToolFailure("Unknown view_type \"" + options.view_type + "\"");

    m_viewer.reset(new libvgcode::Viewer());
    libvgcode::Viewer& viewer = *m_viewer;
    viewer.init(reinterpret_cast<const char*>(::glGetString(GL_VERSION)));

    // The colours as the Preview takes them: the filaments', then for the color print view each color change's and
    // grey for pauses and custom G-code.
    const std::vector<std::string> tool_colors = plater.get_extruder_colors_from_plater_config(&result);
    std::vector<std::string>       color_print_colors;
    const Model&                   model = plater.model();
    if (const auto codes = model.plates_custom_gcodes.find(options.plate); codes != model.plates_custom_gcodes.end() && !codes->second.gcodes.empty()) {
        color_print_colors = tool_colors;
        for (const CustomGCode::Item& item : codes->second.gcodes)
            if (item.type == CustomGCode::ColorChange)
                color_print_colors.push_back(item.color);
        color_print_colors.push_back("#808080");
    }
    // The belt printers' transform is the Preview's own; the picture is in the machine's frame.
    libvgcode::GCodeInputData data;
    result.lock();
    try {
        data = libvgcode::convert(result, tool_colors, color_print_colors, viewer, nullptr);
    } catch (...) {
        result.unlock();
        throw;
    }
    result.unlock();
    viewer.load(std::move(data));
    const std::size_t count = viewer.get_layers_count();
    if (count == 0)
        throw ToolFailure("Plate " + std::to_string(options.plate) + "'s slice has no layers");

    viewer.set_view_type(view_type);
    if (options.silent) {
        const std::vector<libvgcode::ETimeMode> modes = viewer.get_time_modes();
        if (std::find(modes.begin(), modes.end(), libvgcode::ETimeMode::Stealth) == modes.end())
            throw ToolFailure("time_mode silent needs a printer with a silent mode estimate");
        viewer.set_time_mode(libvgcode::ETimeMode::Stealth);
    }
    if (options.legend != nullptr)
        apply_legend(viewer, *options.legend);

    m_first_layer = 0;
    m_last_layer  = count - 1;
    if (options.layer_range) {
        const auto [first, last] = *options.layer_range;
        if (first < 1 || last < first || std::size_t(last) > count)
            throw ToolFailure("layer_range must be [first, last] with 1 <= first <= last <= " + std::to_string(count));
        m_first_layer = std::size_t(first - 1);
        m_last_layer  = std::size_t(last - 1);
    }
    viewer.set_layers_view_range(libvgcode::Interval::value_type(m_first_layer), libvgcode::Interval::value_type(m_last_layer));

    // What is drawn: the visible range's extrusions, from the bottom of each line.
    const libvgcode::Interval& visible = viewer.get_view_visible_range();
    for (std::size_t i = visible[0]; i <= visible[1] && i < viewer.get_vertices_count(); ++i) {
        const libvgcode::PathVertex& v = viewer.get_vertex_at(i);
        if (!v.is_extrusion() || !viewer.is_extrusion_role_visible(v.role))
            continue;
        const Vec3d at(v.position[0], v.position[1], v.position[2]);
        m_content.merge(at);
        m_content.merge(Vec3d(at.x(), at.y(), at.z() - v.height));
    }

    if (options.show_shells) {
        m_shells = std::make_unique<GLVolumeCollection>();
        m_shells->set_show_sinking_contours(false);
        PrintBase*            print_base = nullptr;
        GCodeProcessorResult* unused     = nullptr;
        int                   index      = -1;
        plater.get_partplate_list().get_plate(options.plate)->get_print(&print_base, &unused, &index);
        const Print* print = dynamic_cast<const Print*>(print_base);
        if (print != nullptr) {
            for (const PrintObject* object : print->objects()) {
                const ModelObject* mo = object->model_object();
                const auto         at = std::find_if(model.objects.begin(), model.objects.end(),
                                                     [mo](const ModelObject* o) { return o->id() == mo->id(); });
                if (at == model.objects.end())
                    continue;
                std::vector<int> instances;
                for (int i = 0; i < int(mo->instances.size()); ++i)
                    if (mo->instances[std::size_t(i)]->is_printable())
                        instances.push_back(i);
                const std::size_t first = m_shells->volumes.size();
                m_shells->load_object(mo, int(at - model.objects.begin()), instances, "object", true, false);
                // On a raft, the object starts at the raft's top, as the Preview's shells.
                const double z_min = object->slicing_parameters().object_print_z_min;
                for (std::size_t i = first; z_min != 0. && i < m_shells->volumes.size(); ++i) {
                    GLVolume* volume = m_shells->volumes[i];
                    volume->set_volume_offset(volume->get_volume_offset() +
                                              volume->get_instance_transformation().get_matrix_no_offset().inverse() * (z_min * Vec3d::UnitZ()));
                }
            }
        }
        auto& volumes = m_shells->volumes;
        volumes.erase(std::remove_if(volumes.begin(), volumes.end(),
                                     [](GLVolume* v) {
                                         if (!v->is_modifier)
                                             return false;
                                         delete v;
                                         return true;
                                     }),
                      volumes.end());
        for (GLVolume* volume : volumes) {
            volume->zoom_to_volumes    = false;
            volume->force_native_color = true;
            volume->color.a(0.25f);
            volume->set_render_color();
        }
    }
}

PreviewPass::~PreviewPass() = default;

BoundingBoxf3 PreviewPass::shells_box() const
{
    BoundingBoxf3 box;
    if (m_shells != nullptr)
        for (const GLVolume* volume : m_shells->volumes)
            box.merge(volume->transformed_bounding_box());
    return box;
}

void PreviewPass::draw(const RenderCamera& camera)
{
    libvgcode::Viewer& viewer = *m_viewer;
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthFunc(GL_LESS));
    glsafe(::glDisable(GL_BLEND));
    // As the Preview tab draws without its realistic view: no shadow, its tone and light.
    viewer.set_shadow_map(4, libvgcode::Mat4x4{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, 0.f, 0.f);
    viewer.set_tone(1.f, 1.15f);
    viewer.set_light_top_dir({-0.4574957f, 0.4574957f, 0.7624929f});
    viewer.set_gloss(false);
    viewer.set_clipping_plane({0.f, 0.f, 0.f, 1.f});
    const Matrix4f          view_f       = camera.view.matrix().cast<float>();
    const Matrix4f          projection_f = camera.projection.matrix().cast<float>();
    const libvgcode::Mat4x4 view         = libvgcode::convert(view_f);
    const libvgcode::Mat4x4 projection   = libvgcode::convert(projection_f);
    viewer.render(view, projection);
    if (viewer.has_translucent_toolpaths())
        viewer.render_translucent(view, projection);

    if (m_shells == nullptr || m_shells->volumes.empty())
        return;
    GLShaderProgram* shader = wxGetApp().get_shader("gouraud_light");
    if (shader == nullptr)
        return;
    glsafe(::glDepthMask(GL_FALSE));
    shader->start_using();
    shader->set_uniform("emission_factor", 0.1f);
    shader->set_uniform("z_far", camera.far_z);
    shader->set_uniform("z_near", camera.near_z);
    m_shells->render(GLVolumeCollection::ERenderType::Transparent, false, camera.view, camera.projection);
    shader->set_uniform("emission_factor", 0.f);
    shader->stop_using();
    glsafe(::glDepthMask(GL_TRUE));
}

json PreviewPass::legend() const
{
    const libvgcode::Viewer& viewer = *m_viewer;
    const libvgcode::EViewType type = viewer.get_view_type();
    json out{{"view_type", GCodeViewer::view_type_to_config_name(type)}};
    const auto filament_rows = [&viewer]() {
        json                               rows   = json::array();
        const libvgcode::PaletteWithAlpha& colors = viewer.get_tool_colors();
        for (const uint8_t id : viewer.get_used_extruders_ids()) {
            json row{{"key", "filament_" + std::to_string(int(id) + 1)}};
            if (id < colors.size())
                row["color"] = hex({colors[id][0], colors[id][1], colors[id][2]});
            rows.push_back(std::move(row));
        }
        return rows;
    };
    switch (type) {
    case libvgcode::EViewType::FeatureType: {
        json rows = json::array();
        for (const libvgcode::EGCodeExtrusionRole role : viewer.get_extrusion_roles())
            rows.push_back({{"key", legend_feature_key(role)},
                            {"color", hex(viewer.get_extrusion_role_color(role))},
                            {"time_s", rounded(viewer.get_extrusion_role_estimated_time(role), 10.)},
                            {"visible", viewer.is_extrusion_role_visible(role)}});
        out["rows"] = std::move(rows);
        break;
    }
    case libvgcode::EViewType::Summary:
    case libvgcode::EViewType::ColorPrint:
    case libvgcode::EViewType::Tool: out["rows"] = filament_rows(); break;
    default: {
        const libvgcode::ColorRange& range  = viewer.get_color_range(type);
        const std::array<float, 2>&  bounds = range.get_range();
        json                         values = json::array();
        if (bounds[0] <= bounds[1])
            for (const float value : range.get_values())
                values.push_back({{"value", rounded(value, 1e3)}, {"color", hex(range.get_color_at(value))}});
        out["range"] = {{"min", rounded(bounds[0], 1e3)}, {"max", rounded(bounds[1], 1e3)}, {"values", std::move(values)}};
        break;
    }
    }
    json options = json::array();
    for (const libvgcode::EOptionType option : viewer.get_options())
        if (const char* name = legend_option_key(option); name != nullptr && viewer.is_option_visible(option))
            options.push_back({{"key", name}, {"color", hex(viewer.get_option_color(option))}});
    out["options"] = std::move(options);
    out["time_mode"] = viewer.get_time_mode() == libvgcode::ETimeMode::Stealth ? "silent" : "normal";
    out["estimated_time_s"] = rounded(viewer.get_estimated_time(), 10.);
    return out;
}

json PreviewPass::layers() const
{
    const std::vector<float> zs = m_viewer->get_layers_zs();
    const auto z = [&zs](std::size_t i) { return i < zs.size() ? rounded(zs[i], 1e3) : 0.; };
    return {{"count", m_viewer->get_layers_count()},
            {"first", m_first_layer + 1},
            {"last", m_last_layer + 1},
            {"z", {z(m_first_layer), z(m_last_layer)}}};
}

}}} // namespace Slic3r::GUI::Mcp
