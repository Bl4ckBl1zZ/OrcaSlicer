#pragma once

#include <string>

// The settings an AI agent may not write (docs/HLSD/mcp-server.md, "Safety gates"). No wx here: this header is part
// of the library libslic3r_automation, which is built without wx, so its tests run without the GUI.
namespace Slic3r { namespace GUI { namespace Mcp {

// Why a setting is out of an agent's reach.
//   Script   a program the app runs on export (post_process).
//   Network  where the app sends files and with which credentials: the print host and its login, the printer agent.
//   Plugin   which plug-in runs, which can install software: plug-in pickers and their overrides.
//   Code     G-code text the printer runs as it is: the start, end, layer change and other custom G-code. An agent
//            writes it only while the user allows it (Preferences, "Allow AI agents to edit G-code settings").
enum class GuardedKind { None, Script, Network, Plugin, Code };

// `key`'s kind, by the print config's definition of it. A key the definition does not know is None: the caller
// refuses it as unknown anyway.
GuardedKind guarded_kind(const std::string& key);

// The kind's id in a refusal's details: "", "script", "network", "plugin" or "gcode".
const char* guarded_kind_name(GuardedKind kind);

// Whether an agent's call may write `key`: not Script, Network or Plugin, and Code only when `gcode_allowed`.
bool agent_may_write(const std::string& key, bool gcode_allowed);

}}} // namespace Slic3r::GUI::Mcp
