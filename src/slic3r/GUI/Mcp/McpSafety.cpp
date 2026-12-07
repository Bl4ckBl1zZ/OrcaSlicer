#include "McpSafety.hpp"

#include "McpConfigGuard.hpp"
#include "McpPaths.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <wx/app.h>
#include <wx/stdpaths.h>
#include <wx/string.h>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <ios>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

const char* refusal_reason(GuardedKind kind)
{
    switch (kind) {
    case GuardedKind::Script: return "post-processing scripts are programs the app runs on export.";
    case GuardedKind::Network: return "they say where the app sends files and hold the printer's address or credentials.";
    case GuardedKind::Plugin: return "choosing a plug-in can install software.";
    case GuardedKind::Code:
        return "they are G-code text, which the printer runs as it is, and the user has not allowed AI agents to edit G-code. Ask "
               "the user to switch on \"Allow AI agents to edit G-code settings\" in Preferences, AI features, if they want this. "
               "No tool can change it.";
    case GuardedKind::None: break;
    }
    return "";
}

ToolFailure refusal_of(GuardedKind kind, const std::vector<std::string>& keys)
{
    json details{{"code", "forbidden_key"}, {"keys", keys}, {"kind", guarded_kind_name(kind)}};
    if (kind == GuardedKind::Code)
        details["preference"] = kPrefGcodeEdit;
    return ToolFailure("AI agents may not change " + boost::algorithm::join(keys, ", ") + ": " + refusal_reason(kind), std::move(details));
}

// The folders of a ';'-separated list; relative entries are dropped, as a folder is compared by its absolute path.
std::vector<fs::path> folders(const std::string& list)
{
    std::vector<fs::path> out;
    std::size_t           start = 0;
    while (start <= list.size()) {
        const std::size_t end  = list.find(';', start);
        const std::string item = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (const fs::path folder = path_from_utf8(item); !item.empty() && folder.is_absolute())
            out.push_back(folder);
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return out;
}

// Whether a preset file's `value` for `key` sets it: something other than empty or the key's default.
bool sets_value(const ConfigOptionDef& def, const json& value)
{
    std::vector<std::string> items;
    const auto               text = [](const json& v) { return v.is_string() ? v.get<std::string>() : v.is_null() ? std::string() : v.dump(); };
    if (value.is_array())
        std::transform(value.begin(), value.end(), std::back_inserter(items), text);
    else
        items.push_back(text(value));
    const std::string fallback = def.default_value && def.type != coStrings ? def.default_value->serialize() : std::string();
    return std::any_of(items.begin(), items.end(), [&fallback](const std::string& s) { return !s.empty() && s != fallback; });
}

// The keys a preset's JSON sets that an agent may not write.
void guarded_keys_of(const std::string& text, bool gcode_allowed, std::vector<std::string>& out)
{
    const json preset = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!preset.is_object())
        return;
    for (auto it = preset.begin(); it != preset.end(); ++it) {
        const ConfigOptionDef* def = print_config_def.get(it.key());
        if (def != nullptr && !agent_may_write(it.key(), gcode_allowed) && sets_value(*def, it.value()) &&
            std::find(out.begin(), out.end(), it.key()) == out.end())
            out.push_back(it.key());
    }
}

// The keys an archive's preset JSON files set that an agent may not write.
void guarded_keys_of_archive(const std::string& file, bool gcode_allowed, std::vector<std::string>& out)
{
    MZ_Archive archive;
    if (!open_zip_reader(&archive.arch, file))
        return;
    const mz_uint count = mz_zip_reader_get_num_files(&archive.arch);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive.arch, i, &stat) || stat.m_is_directory ||
            !boost::iends_with(std::string(stat.m_filename), ".json"))
            continue;
        std::size_t size = 0;
        void*       data = mz_zip_reader_extract_to_heap(&archive.arch, i, &size, 0);
        if (data == nullptr)
            continue;
        const std::string text(static_cast<const char*>(data), size);
        mz_free(data);
        guarded_keys_of(text, gcode_allowed, out);
    }
    close_zip_reader(&archive.arch);
}

// The keys a G-code file's settings change from the presets in use that an agent may not write.
void guarded_keys_of_gcode(const std::string& file, bool gcode_allowed, std::vector<std::string>& out)
{
    DynamicPrintConfig loaded;
    try {
        loaded.load_from_gcode_file(file, ForwardCompatibilitySubstitutionRule::EnableSilent);
    } catch (const std::exception&) {
        return;
    }
    const DynamicPrintConfig current = wxGetApp().preset_bundle->full_config();
    for (const std::string& key : loaded.keys()) {
        if (agent_may_write(key, gcode_allowed))
            continue;
        const ConfigOption* now = current.option(key);
        if (now == nullptr || now->serialize() != loaded.option(key)->serialize())
            out.push_back(key);
    }
}

} // namespace

bool gcode_edit_allowed()
{
    if (wxTheApp == nullptr)
        return false;
    const AppConfig* config = wxGetApp().app_config;
    return config != nullptr && config->get_bool(kPrefGcodeEdit);
}

std::optional<ToolFailure> config_write_refusal(const std::vector<std::string>& keys)
{
    const bool               gcode_allowed = gcode_edit_allowed();
    GuardedKind              kind          = GuardedKind::None;
    std::vector<std::string> refused;
    for (const std::string& key : keys) {
        if (agent_may_write(key, gcode_allowed))
            continue;
        const GuardedKind k = guarded_kind(key);
        if (kind == GuardedKind::None)
            kind = k;
        if (k == kind)
            refused.push_back(key);
    }
    if (refused.empty())
        return std::nullopt;
    return refusal_of(kind, refused);
}

void check_config_writes(const ToolContext& ctx, const std::vector<std::string>& keys)
{
    if (ctx.person())
        return;
    if (std::optional<ToolFailure> refusal = config_write_refusal(keys))
        throw *refusal;
}

void check_config_writes(const ToolContext& ctx, const json& values)
{
    if (ctx.person() || !values.is_object())
        return;
    std::vector<std::string> keys;
    for (auto it = values.begin(); it != values.end(); ++it)
        keys.push_back(it.key());
    check_config_writes(ctx, keys);
}

void check_gcode_text(const ToolContext& ctx, const std::string& what)
{
    if (!ctx.person() && !gcode_edit_allowed())
        throw refusal_of(GuardedKind::Code, {what});
}

void check_preset_file(const ToolContext& ctx, const std::string& path)
{
    if (ctx.person() || path.empty())
        return;
    const bool               gcode_allowed = gcode_edit_allowed();
    std::vector<std::string> keys;
    if (is_gcode_file(path))
        guarded_keys_of_gcode(path, gcode_allowed, keys);
    else if (boost::iends_with(path, ".json")) {
        boost::nowide::ifstream in(path, std::ios::binary);
        if (!in)
            return;
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        guarded_keys_of(text, gcode_allowed, keys);
    } else
        guarded_keys_of_archive(path, gcode_allowed, keys);
    if (std::optional<ToolFailure> refusal = config_write_refusal(keys)) {
        refusal->details["path"] = path;
        throw *refusal;
    }
}

void install_path_limits()
{
    // The user's folders, asked for once: wxStandardPaths belongs to the UI thread, the provider runs on any.
    std::vector<fs::path>  user_dirs;
    const wxStandardPaths& paths = wxStandardPaths::Get();
    for (const wxStandardPaths::Dir dir : {wxStandardPaths::Dir_Documents, wxStandardPaths::Dir_Downloads, wxStandardPaths::Dir_Desktop})
        if (const wxString folder = paths.GetUserDir(dir); !folder.empty())
            user_dirs.push_back(path_from_utf8(into_u8(folder)));
    set_path_limits_provider([user_dirs]() -> std::optional<PathLimits> {
        if (wxTheApp == nullptr)
            return std::nullopt;
        const AppConfig* config = wxGetApp().app_config;
        if (config == nullptr)
            return std::nullopt;
        PathLimits        limits;
        const std::string read = config->get(kPrefReadRoots);
        limits.read            = read.empty() ? user_dirs : folders(read);
        limits.write           = folders(config->get(kPrefWriteRoots));
        if (const char* extra = boost::nowide::getenv("ORCA_MCP_ROOTS"); extra != nullptr)
            for (const fs::path& folder : folders(extra)) {
                limits.read.push_back(folder);
                limits.write.push_back(folder);
            }
        limits.app_dirs = {path_from_utf8(data_dir()), path_from_utf8(resources_dir()).parent_path()};
        return limits;
    });
}

json path_roots_json()
{
    const std::optional<PathLimits> limits = path_limits();
    if (!limits)
        return nullptr;
    json out{{"read", json::array()}, {"write", json::array()}};
    for (const fs::path& folder : limits->read)
        out["read"].push_back(path_to_utf8(folder));
    for (const fs::path& folder : limits->write)
        out["write"].push_back(path_to_utf8(folder));
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
