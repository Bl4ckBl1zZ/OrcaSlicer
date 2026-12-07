#pragma once

#include "McpConfigGuard.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <vector>

// What a project file (3MF) may bring in when an agent opens or imports it (docs/HLSD/mcp-server.md, "Safety gates").
// The app's own check, the "Modified G-code" / "Customized Preset" question, relies on a list the file itself gives,
// skips published projects, and covers neither the plates' custom G-code, post-processing scripts, plug-ins nor the
// printer's network settings. So after an agent's load the project tools compare what the file brought with the
// user's own presets (McpConfigGuard.hpp has the kinds):
//   Code     G-code text that differs from the user's presets, and the plates' custom G-code: the load is undone and
//            refused (untrusted_gcode) unless the agent was allowed to trust it.
//   Script, Plugin, Network   put back to the user's values (reset_unsafe()), in the edited presets and in the presets
//            that came with the file, so discarding the changes cannot bring them back.
// "The user's presets": every preset in the library before the load that did not itself come from a project file (not
// project-embedded, not external). A preset of the file is compared with its nearest ancestor (inherits) that is one,
// else with the defaults.
//
// UI thread only.
namespace Slic3r {

class Model;

namespace GUI { namespace Mcp { namespace LoadGuard {

// The library before a load.
struct Library
{
    std::set<std::string>              print, filament, printer;
    std::map<std::string, std::string> project_code; // the project config's G-code options, serialized
};
Library snapshot();

struct Finding
{
    std::string scope; // "process", "printer", "filament", "project", "plate", "object", "part" or "layer range"
    std::string owner; // the preset's or the object's name
    std::string key;   // the option's key; "custom_gcode" for a plate's custom G-code
    GuardedKind kind = GuardedKind::None;
    int         slot = 0; // the filament slot or the plate, 1-based; 0 where neither applies
};
nlohmann::json to_json(const std::vector<Finding>& findings);

// After a load: G-code of the selected presets and of the project config that the user's presets do not have, and the
// plates' custom G-code.
std::vector<Finding> foreign_code(const Library& library, const Model& model);

// After a load: puts script, plug-in and network values back to the user's. Returns what changed. A settings tab that
// refuses the values throws.
std::vector<Finding> reset_unsafe(const Library& library);

// Removes the Code (unless `keep_code`), Script, Plugin and Network options from the settings of objects
// [first_object, end), their parts and their height ranges. Returns what was removed.
std::vector<Finding> strip_model(Model& model, std::size_t first_object, bool keep_code);

}}} // namespace GUI::Mcp::LoadGuard

} // namespace Slic3r
