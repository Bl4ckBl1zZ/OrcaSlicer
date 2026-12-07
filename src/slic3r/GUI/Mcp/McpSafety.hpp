#pragma once

#include "slic3r/GUI/CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

// The safety gates on agents' calls (docs/HLSD/mcp-server.md, "Safety gates"): the settings an agent may not write
// (McpConfigGuard.hpp classifies them), and the folders its file arguments may name (McpPaths.hpp checks them). A
// person's pick from the Speed Dial or a menu (ToolContext::person()) passes every gate; every other call, an agent's,
// a replay's, a plug-in's or a Python script's, unrestricted or not, is checked.
namespace Slic3r { namespace GUI { namespace Mcp {

// The preference that lets agents write G-code text: off unless the user switches it on in Preferences. The
// Preferences dialog hides its checkbox from automation and preferences_set refuses it.
inline constexpr const char* kPrefGcodeEdit = "mcp_allow_gcode_edit";
// The folders agents may read and write, ';'-separated, in OrcaSlicer.conf; no row of the Preferences dialog, so no call
// can change them. An empty read list is the user's Documents, Downloads and Desktop; an empty write list is none but
// the automation output folder. The ORCA_MCP_ROOTS environment variable adds folders to both.
inline constexpr const char* kPrefReadRoots  = "mcp_read_roots";
inline constexpr const char* kPrefWriteRoots = "mcp_write_roots";

// Whether the user lets agents write G-code text. Any thread.
bool gcode_edit_allowed();

// The refusal (code `forbidden_key`, details `keys` and `kind`) of an agent's call that writes `keys`, which
// agent_may_write() refuses; nullopt when it refuses none of them. Names the keys of the first kind refused.
std::optional<ToolFailure> config_write_refusal(const std::vector<std::string>& keys);

// Throws config_write_refusal() of `keys`, or of the keys of the `{key: value}` object `values`, unless `ctx` is a
// person's call.
void check_config_writes(const ToolContext& ctx, const std::vector<std::string>& keys);
void check_config_writes(const ToolContext& ctx, const nlohmann::json& values);

// Throws the refusal (`forbidden_key`, kind gcode) of an agent's call that writes G-code text outside the settings,
// `what` (a plate's custom G-code at a layer), unless `ctx` is a person's call or the user allows agents to edit G-code.
void check_gcode_text(const ToolContext& ctx, const std::string& what);

// Throws the refusal of an agent's call that imports presets from `path` (preset_import) when the file sets a key
// the agent may not write. A .json preset, or one inside a .zip or .orca_* archive, is refused for a key it sets to
// something other than empty or the default; a .gcode for a key whose value differs from the presets in use. A file
// that cannot be read is left to the import, which reports it. UI thread.
void check_preset_file(const ToolContext& ctx, const std::string& path);

// Installs the path limits' provider (McpPaths.hpp): the folders above, never the app's data and resources folders. UI
// thread, when the automation runtime starts.
void install_path_limits();

// {read: [...], write: [...]}, the folders in force with their links followed; null when nothing is limited.
nlohmann::json path_roots_json();

}}} // namespace Slic3r::GUI::Mcp
