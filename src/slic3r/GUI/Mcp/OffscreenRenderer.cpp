#include "OffscreenRenderer.hpp"

#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/FacetPaint.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"

#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

const ColorRGBA kRenderBackground{0.93f, 0.94f, 0.95f, 1.f};

namespace {

// Colours chosen to stay apart from typical filament colours.
const ColorRGBA kBedFill{0.78f, 0.80f, 0.82f, 1.f};
const ColorRGBA kGridFine{0.66f, 0.68f, 0.70f, 1.f};
const ColorRGBA kGridBold{0.45f, 0.47f, 0.50f, 1.f};
const ColorRGBA kBedBorder{0.20f, 0.22f, 0.25f, 1.f};
const ColorRGBA kAxisX{0.85f, 0.10f, 0.10f, 1.f};
const ColorRGBA kAxisY{0.10f, 0.60f, 0.10f, 1.f};
const ColorRGBA kAxisZ{0.10f, 0.25f, 0.90f, 1.f};
const ColorRGBA kHighlight{1.f, 0.42f, 0.f, 1.f};
const ColorRGBA kWipeTower{0.85f, 0.85f, 0.60f, 1.f};
const ColorRGBA kSeamEnforcer{0.2f, 0.4f, 1.f, 1.f};
const ColorRGBA kFuzzySkin{0.25f, 0.75f, 0.35f, 1.f};
const ColorRGBA kOverhang{1.f, 0.35f, 0.f, 1.f};
const float     kTranslucentAlpha = 0.35f;

ColorRGBA type_color(ModelVolumeType type)
{
    switch (type) {
    case ModelVolumeType::MODEL_PART: return {0.70f, 0.72f, 0.74f, 1.f};
    case ModelVolumeType::NEGATIVE_VOLUME: return {0.25f, 0.25f, 0.28f, 1.f};
    case ModelVolumeType::PARAMETER_MODIFIER: return {0.95f, 0.78f, 0.10f, 1.f};
    case ModelVolumeType::SUPPORT_BLOCKER: return {0.90f, 0.15f, 0.15f, 1.f};
    case ModelVolumeType::SUPPORT_ENFORCER: return {0.15f, 0.35f, 0.95f, 1.f};
    default: return {0.65f, 0.20f, 0.80f, 1.f}; // precise seams
    }
}

ColorRGBA palette_color(std::size_t index)
{
    static const std::array<ColorRGBA, 10> palette{{{0.12f, 0.47f, 0.71f, 1.f},
                                                    {1.00f, 0.50f, 0.05f, 1.f},
                                                    {0.17f, 0.63f, 0.17f, 1.f},
                                                    {0.84f, 0.15f, 0.16f, 1.f},
                                                    {0.58f, 0.40f, 0.74f, 1.f},
                                                    {0.55f, 0.34f, 0.29f, 1.f},
                                                    {0.89f, 0.47f, 0.76f, 1.f},
                                                    {0.50f, 0.50f, 0.50f, 1.f},
                                                    {0.74f, 0.74f, 0.13f, 1.f},
                                                    {0.09f, 0.75f, 0.81f, 1.f}}};
    return palette[index % palette.size()];
}

void draw_model(GLShaderProgram& shader, GLModel::Geometry&& data, const ColorRGBA& color)
{
    GLModel model;
    model.init_from(std::move(data));
    model.set_color(color);
    model.render(&shader);
}

void draw_lines(GLShaderProgram& shader, const std::vector<std::pair<Vec3f, Vec3f>>& segments, const ColorRGBA& color)
{
    if (segments.empty())
        return;
    GLModel::Geometry data;
    data.format = {GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3};
    data.reserve_vertices(segments.size() * 2);
    data.reserve_indices(segments.size() * 2);
    unsigned int index = 0;
    for (const auto& [a, b] : segments) {
        data.add_vertex(a);
        data.add_vertex(b);
        data.add_line(index, index + 1);
        index += 2;
    }
    draw_model(shader, std::move(data), color);
}

// Whether `targets` name the part (object, volume) of instance (object, instance).
bool named(const Ops::Targets& targets, int object, int volume, int instance)
{
    const auto has = [](const auto& list, const auto& item) { return std::find(list.begin(), list.end(), item) != list.end(); };
    return has(targets.objects, object) || has(targets.instances, std::make_pair(object, instance)) || has(targets.parts, std::make_pair(object, volume));
}

} // namespace

std::string hex_color(const ColorRGBA& color) { return encode_color(color); }

// ---- the framebuffer --------------------------------------------------------------------------------------------

struct OffscreenTarget::State
{
    int    width   = 0;
    int    height  = 0;
    GLint  samples = 0;
    GLuint fbo = 0, color = 0, depth = 0;
    // What the canvas had, put back when the target goes.
    GLint     viewport[4]{0, 0, 0, 0};
    GLint     draw_fbo = 0, read_fbo = 0, program = 0, vao = 0;
    GLint     blend_src_rgb = 0, blend_dst_rgb = 0, blend_src_a = 0, blend_dst_a = 0, depth_func = GL_LESS;
    GLfloat   clear_color[4]{0.f, 0.f, 0.f, 0.f};
    GLboolean depth_mask = GL_TRUE;
    bool      depth_test = false, blend = false, cull = false, scissor = false;

    void save()
    {
        glsafe(::glGetIntegerv(GL_VIEWPORT, viewport));
        glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo));
        glsafe(::glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo));
        glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &program));
        glsafe(::glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao));
        glsafe(::glGetIntegerv(GL_BLEND_SRC_RGB, &blend_src_rgb));
        glsafe(::glGetIntegerv(GL_BLEND_DST_RGB, &blend_dst_rgb));
        glsafe(::glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_src_a));
        glsafe(::glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_dst_a));
        glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &depth_func));
        glsafe(::glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color));
        glsafe(::glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask));
        depth_test = ::glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
        blend      = ::glIsEnabled(GL_BLEND) == GL_TRUE;
        cull       = ::glIsEnabled(GL_CULL_FACE) == GL_TRUE;
        scissor    = ::glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    }

    void restore()
    {
        const auto set = [](GLenum cap, bool on) {
            if (on)
                ::glEnable(cap);
            else
                ::glDisable(cap);
        };
        ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(draw_fbo));
        ::glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read_fbo));
        ::glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        ::glUseProgram(GLuint(program));
        ::glBindVertexArray(GLuint(vao));
        ::glBlendFuncSeparate(GLenum(blend_src_rgb), GLenum(blend_dst_rgb), GLenum(blend_src_a), GLenum(blend_dst_a));
        ::glDepthFunc(GLenum(depth_func));
        ::glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
        ::glDepthMask(depth_mask);
        set(GL_DEPTH_TEST, depth_test);
        set(GL_BLEND, blend);
        set(GL_CULL_FACE, cull);
        set(GL_SCISSOR_TEST, scissor);
        // The canvas's own glsafe checks must not see an error of ours.
        while (::glGetError() != GL_NO_ERROR) {}
    }

    void release()
    {
        if (depth != 0)
            ::glDeleteRenderbuffers(1, &depth);
        if (color != 0)
            ::glDeleteRenderbuffers(1, &color);
        if (fbo != 0)
            ::glDeleteFramebuffers(1, &fbo);
        depth = color = fbo = 0;
    }
};

OffscreenTarget::OffscreenTarget(GLCanvas3D& canvas, int width, int height) : m_state(std::make_unique<State>())
{
    if (!canvas.is_initialized())
        throw ToolFailure("The 3D view has not been drawn yet; show it once (view_set {\"tab\": \"prepare\"}) and call again");
    if (!canvas.make_current_for_postinit())
        throw ToolFailure("The 3D view's OpenGL context can't be made current, as when the window is not on screen");
    if (OpenGLManager::get_framebuffers_type() != OpenGLManager::EFramebufferType::Arb)
        throw ToolFailure("This OpenGL driver has no framebuffer objects, which view_render draws into");
    while (::glGetError() != GL_NO_ERROR) {}
    State& s = *m_state;
    s.save();
    s.width  = width;
    s.height = height;
    GLint max_size = 0, max_samples = 0;
    glsafe(::glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &max_size));
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    if (width > max_size || height > max_size) {
        s.restore();
        throw ToolFailure("This GPU draws pictures of at most " + std::to_string(max_size) + " pixels a side");
    }
    s.samples = std::min<GLint>(4, max_samples);
    const auto make = [&s](GLint samples) {
        s.release();
        glsafe(::glGenFramebuffers(1, &s.fbo));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, s.fbo));
        for (const auto& [buffer, format, attachment] : {std::make_tuple(&s.color, GLenum(GL_RGBA8), GLenum(GL_COLOR_ATTACHMENT0)),
                                                         std::make_tuple(&s.depth, GLenum(GL_DEPTH_COMPONENT24), GLenum(GL_DEPTH_ATTACHMENT))}) {
            glsafe(::glGenRenderbuffers(1, buffer));
            glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, *buffer));
            if (samples > 1)
                glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, s.width, s.height));
            else
                glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, format, s.width, s.height));
            glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER, *buffer));
        }
        const GLenum draw_buffers[] = {GL_COLOR_ATTACHMENT0};
        glsafe(::glDrawBuffers(1, draw_buffers));
        return ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    };
    // Multisampled for smooth edges, else plain.
    if (!(s.samples > 1 && make(s.samples))) {
        s.samples = 0;
        if (!make(0)) {
            s.release();
            s.restore();
            throw ToolFailure("The OpenGL driver refused view_render's framebuffer");
        }
    }
    glsafe(::glViewport(0, 0, width, height));
    glsafe(::glDisable(GL_SCISSOR_TEST));
    glsafe(::glClearColor(kRenderBackground.r(), kRenderBackground.g(), kRenderBackground.b(), 1.f));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthFunc(GL_LESS));
    glsafe(::glDisable(GL_BLEND));
}

OffscreenTarget::~OffscreenTarget()
{
    m_state->release();
    m_state->restore();
}

wxImage OffscreenTarget::read()
{
    State&                     s = *m_state;
    std::vector<unsigned char> rgba(std::size_t(s.width) * std::size_t(s.height) * 4);
    GLuint                     resolve_fbo = 0, resolve_color = 0;
    if (s.samples > 1) {
        // A multisampled buffer is read through a plain one.
        glsafe(::glGenFramebuffers(1, &resolve_fbo));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));
        glsafe(::glGenRenderbuffers(1, &resolve_color));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, resolve_color));
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, s.width, s.height));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, resolve_color));
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo));
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
        glsafe(::glBlitFramebuffer(0, 0, s.width, s.height, 0, 0, s.width, s.height, GL_COLOR_BUFFER_BIT, GL_NEAREST));
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
    } else {
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo));
    }
    GLint pack = 4;
    glsafe(::glGetIntegerv(GL_PACK_ALIGNMENT, &pack));
    glsafe(::glPixelStorei(GL_PACK_ALIGNMENT, 1));
    glsafe(::glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data()));
    glsafe(::glPixelStorei(GL_PACK_ALIGNMENT, pack));
    if (resolve_fbo != 0) {
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, s.fbo));
        glsafe(::glDeleteRenderbuffers(1, &resolve_color));
        glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
    }
    // OpenGL gives the bottom row first.
    wxImage        image(s.width, s.height, false);
    unsigned char* rgb = image.GetData();
    for (int y = 0; y < s.height; ++y) {
        const unsigned char* row = rgba.data() + std::size_t(s.height - 1 - y) * std::size_t(s.width) * 4;
        for (int x = 0; x < s.width; ++x, rgb += 3) {
            rgb[0] = row[4 * x];
            rgb[1] = row[4 * x + 1];
            rgb[2] = row[4 * x + 2];
        }
    }
    return image;
}

// ---- the bed ----------------------------------------------------------------------------------------------------

void draw_bed(const RenderCamera& camera, const BoundingBoxf3& plate, const Vec3d& origin)
{
    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;
    shader->start_using();
    shader->set_uniform("view_model_matrix", camera.view);
    shader->set_uniform("projection_matrix", camera.projection);
    const float x0 = float(plate.min.x()), x1 = float(plate.max.x());
    const float y0 = float(plate.min.y()), y1 = float(plate.max.y());
    // Just below z 0, so first layers sit on it.
    const float z_fill = -0.06f, z_line = -0.03f;
    glsafe(::glDisable(GL_CULL_FACE));
    // Seen from below, a solid plate would hide everything.
    if (camera.position.z() > 0.) {
        GLModel::Geometry data;
        data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3};
        data.add_vertex(Vec3f(x0, y0, z_fill));
        data.add_vertex(Vec3f(x1, y0, z_fill));
        data.add_vertex(Vec3f(x1, y1, z_fill));
        data.add_vertex(Vec3f(x0, y1, z_fill));
        data.add_triangle(0, 1, 2);
        data.add_triangle(0, 2, 3);
        draw_model(*shader, std::move(data), kBedFill);
    }
    std::vector<std::pair<Vec3f, Vec3f>> fine, bold;
    const float                          ox = float(origin.x()), oy = float(origin.y());
    for (int i = int(std::ceil((x0 - ox) / 10.f)); ox + 10.f * float(i) <= x1; ++i) {
        const float x = ox + 10.f * float(i);
        (i % 5 == 0 ? bold : fine).emplace_back(Vec3f(x, y0, z_line), Vec3f(x, y1, z_line));
    }
    for (int i = int(std::ceil((y0 - oy) / 10.f)); oy + 10.f * float(i) <= y1; ++i) {
        const float y = oy + 10.f * float(i);
        (i % 5 == 0 ? bold : fine).emplace_back(Vec3f(x0, y, z_line), Vec3f(x1, y, z_line));
    }
    draw_lines(*shader, fine, kGridFine);
    draw_lines(*shader, bold, kGridBold);
    draw_lines(*shader,
               {{Vec3f(x0, y0, z_line), Vec3f(x1, y0, z_line)},
                {Vec3f(x1, y0, z_line), Vec3f(x1, y1, z_line)},
                {Vec3f(x1, y1, z_line), Vec3f(x0, y1, z_line)},
                {Vec3f(x0, y1, z_line), Vec3f(x0, y0, z_line)}},
               kBedBorder);
    // A tenth of the plate long.
    const float len = 0.1f * std::max(x1 - x0, y1 - y0), oz = 0.02f;
    draw_lines(*shader, {{Vec3f(ox, oy, oz), Vec3f(ox + len, oy, oz)}}, kAxisX);
    draw_lines(*shader, {{Vec3f(ox, oy, oz), Vec3f(ox, oy + len, oz)}}, kAxisY);
    draw_lines(*shader, {{Vec3f(ox, oy, oz), Vec3f(ox, oy, oz + len)}}, kAxisZ);
    glsafe(::glEnable(GL_CULL_FACE));
    shader->stop_using();
}

json bed_legend()
{
    return {{"fill", hex_color(kBedFill)}, {"grid_mm", 10}, {"bold_grid_mm", 50}, {"axes", "X red, Y green, Z blue, from the plate's origin"}};
}

// ---- the editor pass --------------------------------------------------------------------------------------------

EditorPass::EditorPass(GLCanvas3D& canvas, Model& model, PartPlateList& plates, const EditorOptions& options)
    : m_model(model), m_options(options)
{
    const bool                 alone = options.targets != nullptr && !options.highlight;
    std::map<int, std::size_t> object_order;
    for (GLVolume* volume : canvas.get_volumes().volumes) {
        if (volume == nullptr || !volume->model.is_initialized())
            continue;
        const int object = volume->object_idx(), part = volume->volume_idx(), instance = volume->instance_idx();
        if (volume->is_wipe_tower) {
            // The plate's own, whose object index is 1000 + the plate's (GLCanvas3D::reload_scene()).
            if (alone || object != 1000 + options.plate)
                continue;
            m_items.push_back({volume, ColorRGBA(kWipeTower.r(), kWipeTower.g(), kWipeTower.b(), kTranslucentAlpha), true, 0.});
            m_colors["wipe_tower"] = hex_color(kWipeTower);
            continue;
        }
        if (object < 0 || object >= int(model.objects.size()) || part < 0)
            continue;
        const ModelObject& mo = *model.objects[std::size_t(object)];
        if (part >= int(mo.volumes.size()) || instance < 0 || instance >= int(mo.instances.size()))
            continue;
        if (instance_plate(plates, object, instance) != options.plate)
            continue;
        const bool is_named = options.targets != nullptr && named(*options.targets, object, part, instance);
        if (alone && !is_named)
            continue;
        const ModelVolume& mv      = *mo.volumes[std::size_t(part)];
        const bool         is_part = mv.is_model_part();
        if (!is_part && !options.show_modifiers)
            continue;
        ColorRGBA color = type_color(mv.type());
        if (!is_part) {
            m_colors[volume_type_name(mv.type())] = hex_color(color);
        } else if (options.color_by == "type") {
            m_colors["part"] = hex_color(color);
        } else if (options.color_by == "object") {
            const std::size_t order = object_order.emplace(object, object_order.size()).first->second;
            color                   = palette_color(order);
            m_colors[mo.name]       = hex_color(color);
        } else {
            // The filament's colour, set by draw() from the colours it is given.
            color = ColorRGBA(0.f, 0.f, 0.f, 0.f);
        }
        if (options.targets != nullptr && options.highlight && is_named) {
            color                 = kHighlight;
            m_colors["highlight"] = hex_color(kHighlight);
        }
        const bool translucent = !is_part;
        if (translucent)
            color.a(kTranslucentAlpha);
        m_items.push_back({volume, color, translucent, 0.});
        if (is_part) {
            const BoundingBoxf3& box = volume->transformed_bounding_box();
            m_instances[{object, instance}].merge(box);
            if (options.targets == nullptr || is_named)
                m_content.merge(box);
        }
    }
}

json EditorPass::draw(const RenderCamera& camera, const std::vector<ColorRGBA>& filament_colors)
{
    GLShaderProgram* shader = wxGetApp().get_shader("thumbnail");
    if (shader == nullptr)
        throw ToolFailure("The 3D view's shaders are not loaded yet");
    // Opaque volumes first, then the translucent ones back to front without writing depth.
    const Vec3d forward = (camera.look_at - camera.position).normalized();
    for (Item& item : m_items)
        item.depth = forward.dot(item.volume->transformed_bounding_box().center() - camera.position);
    std::stable_sort(m_items.begin(), m_items.end(), [](const Item& a, const Item& b) {
        if (a.translucent != b.translucent)
            return !a.translucent;
        return a.translucent ? a.depth > b.depth : a.depth < b.depth;
    });

    ModelObjectPtrs&       objects = m_model.objects;
    std::vector<ColorRGBA> colors  = filament_colors;
    shader->start_using();
    shader->set_uniform("emission_factor", 0.1f);
    shader->set_uniform("ban_light", false);
    shader->set_uniform("projection_matrix", camera.projection);
    glsafe(::glEnable(GL_CULL_FACE));
    bool blending = false;
    for (const Item& item : m_items) {
        if (item.translucent && !blending) {
            glsafe(::glEnable(GL_BLEND));
            glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
            glsafe(::glDepthMask(GL_FALSE));
            blending = true;
        }
        GLVolume& volume      = *item.volume;
        ColorRGBA color       = item.color;
        const bool by_filament = color.a() == 0.f;
        if (by_filament) {
            // The part's filament, as the Prepare view colours it; its colour painting is drawn in the filaments too.
            const ModelVolume& mv   = *objects[std::size_t(volume.object_idx())]->volumes[std::size_t(volume.volume_idx())];
            const int          slot = mv.extruder_id();
            color = slot >= 1 && slot <= int(colors.size()) ? adjust_color_for_rendering(colors[std::size_t(slot - 1)]) :
                                                              type_color(ModelVolumeType::MODEL_PART);
            color.a(1.f);
            m_colors["filament " + std::to_string(slot)] = hex_color(color);
        }
        const Transform3d world = volume.world_matrix();
        shader->set_uniform("volume_world_matrix", world);
        shader->set_uniform("view_model_matrix", camera.view * world);
        const Matrix3d view_normal = camera.view.linear() * world.linear().inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal);
        // The user's selection, hover and a gizmo's dimming are no part of the picture; the volume's own colour comes
        // back for the 3D view's next frame.
        const ColorRGBA model_color = volume.model.get_color();
        const bool      was_active = volume.is_active, was_selected = volume.selected;
        volume.is_active = true;
        volume.selected  = false;
        volume.model.set_color(color);
        volume.simple_render(shader, objects, colors, false, !by_filament);
        volume.model.set_color(model_color);
        volume.is_active = was_active;
        volume.selected  = was_selected;
    }
    shader->stop_using();
    if (blending) {
        glsafe(::glDisable(GL_BLEND));
        glsafe(::glDepthMask(GL_TRUE));
    }
    return {{"color_by", m_options.color_by}, {"colors", m_colors}};
}

// ---- overlays ---------------------------------------------------------------------------------------------------

json draw_part_overlay(const std::string& overlay, double overhang_deg, const RenderCamera& camera, const Model& model,
                       const std::map<std::pair<int, int>, BoundingBoxf3>& instances, const std::vector<ColorRGBA>& filament_colors)
{
    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        throw ToolFailure("The 3D view's shaders are not loaded yet");
    GLint depth_func = GL_LESS;
    glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &depth_func));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthFunc(GL_LEQUAL));
    glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glPolygonOffset(-2.f, -4.f));
    shader->start_using();
    shader->set_uniform("projection_matrix", camera.projection);
    const auto draw_its = [&](const Transform3d& world, const indexed_triangle_set& its, const ColorRGBA& color) {
        if (its.indices.empty())
            return;
        GLModel m;
        m.init_from(its);
        m.set_color(color);
        shader->set_uniform("view_model_matrix", camera.view * world);
        m.render(shader);
    };

    const bool          overhang = overlay == "overhang";
    FacetPaint::Channel channel  = FacetPaint::Channel::Support;
    if (overlay == "seam_paint")
        channel = FacetPaint::Channel::Seam;
    else if (overlay == "color_paint")
        channel = FacetPaint::Channel::Color;
    else if (overlay == "fuzzy_skin_paint")
        channel = FacetPaint::Channel::FuzzySkin;
    // Colour paint's states are the filaments; the others' at most blocker.
    const int max_state = channel == FacetPaint::Channel::Color ? int(filament_colors.size()) : int(FacetPaint::max_state(channel));
    const auto state_color = [&](int state) {
        if (channel == FacetPaint::Channel::Color)
            return filament_colors[std::size_t(state - 1)];
        if (channel == FacetPaint::Channel::FuzzySkin)
            return kFuzzySkin;
        if (state == int(EnforcerBlockerType::BLOCKER))
            return TriangleSelectorGUI::blockers_color;
        return channel == FacetPaint::Channel::Seam ? kSeamEnforcer : TriangleSelectorGUI::enforcers_color;
    };
    const auto state_name = [&](int state) -> std::string {
        if (channel == FacetPaint::Channel::Color)
            return "filament " + std::to_string(state);
        if (channel == FacetPaint::Channel::FuzzySkin)
            return "fuzzy_skin";
        return state == int(EnforcerBlockerType::BLOCKER) ? "blocker" : "enforcer";
    };

    const double cos_limit = std::cos(overhang_deg * 3.14159265358979323846 / 180.);
    double       area      = 0.;
    json         states    = json::object();
    for (const auto& [at, box] : instances) {
        (void) box;
        const ModelObject&   object   = *model.objects[std::size_t(at.first)];
        const ModelInstance& instance = *object.instances[std::size_t(at.second)];
        for (const ModelVolume* volume : object.volumes) {
            if (!volume->is_model_part())
                continue;
            const Transform3d world = instance.get_matrix() * volume->get_matrix();
            if (overhang) {
                // As FacetPaint's overhang selector: a face whose normal is within the limit of straight down.
                const indexed_triangle_set& mesh          = volume->mesh().its;
                const Matrix3d              normal_matrix = world.linear().inverse().transpose();
                indexed_triangle_set        its;
                its.vertices = mesh.vertices;
                for (const stl_triangle_vertex_indices& f : mesh.indices) {
                    const Vec3d a = mesh.vertices[f[0]].cast<double>(), b = mesh.vertices[f[1]].cast<double>(),
                                c = mesh.vertices[f[2]].cast<double>();
                    const Vec3d n = (normal_matrix * (b - a).cross(c - a)).normalized();
                    if (-n.z() >= cos_limit - 1e-6) {
                        its.indices.push_back(f);
                        area += 0.5 * ((world * b - world * a).cross(world * c - world * a)).norm();
                    }
                }
                draw_its(world, its, kOverhang);
                continue;
            }
            const FacetsAnnotation& annotation = FacetPaint::annotation(*volume, channel);
            if (annotation.empty())
                continue;
            for (int state = 1; state <= max_state; ++state) {
                const indexed_triangle_set its = annotation.get_facets_strict(*volume, EnforcerBlockerType(state));
                if (its.indices.empty())
                    continue;
                draw_its(world, its, state_color(state));
                states[state_name(state)] = hex_color(state_color(state));
            }
        }
    }
    shader->stop_using();
    glsafe(::glDisable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glDepthFunc(GLenum(depth_func)));
    glsafe(::glEnable(GL_CULL_FACE));
    if (overhang)
        return {{"name", overlay}, {"color", hex_color(kOverhang)}, {"overhang_deg", overhang_deg}, {"area_mm2", rounded(area, 1e2)}};
    return {{"name", overlay}, {"states", std::move(states)}};
}

json objects_in_view(const Model& model, const RenderCamera& camera, const std::map<std::pair<int, int>, BoundingBoxf3>& instances)
{
    json list = json::array();
    for (const auto& [at, box] : instances) {
        double min_u = 1e30, min_v = 1e30, max_u = -1e30, max_v = -1e30;
        bool   any   = false;
        for (const Vec3d& corner : box_corners(box)) {
            Vec2d pixel;
            if (!camera.project(corner, pixel))
                continue;
            any   = true;
            min_u = std::min(min_u, pixel.x());
            max_u = std::max(max_u, pixel.x());
            min_v = std::min(min_v, pixel.y());
            max_v = std::max(max_v, pixel.y());
        }
        Vec2d centre;
        if (!any || !camera.project(box.center(), centre))
            continue;
        const ModelObject& object = *model.objects[std::size_t(at.first)];
        list.push_back({{"object", at.first},
                        {"object_id", object.id().id},
                        {"instance", at.second},
                        {"instance_id", object.instances[std::size_t(at.second)]->id().id},
                        {"name", object.name},
                        {"pixel", {std::lround(centre.x()), std::lround(centre.y())}},
                        {"pixel_box", {std::lround(min_u), std::lround(min_v), std::lround(max_u), std::lround(max_v)}},
                        {"in_picture", centre.x() >= 0. && centre.x() < camera.width && centre.y() >= 0. && centre.y() < camera.height}});
    }
    return list;
}

}}} // namespace Slic3r::GUI::Mcp
