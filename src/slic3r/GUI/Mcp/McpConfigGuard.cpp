#include "McpConfigGuard.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

bool ends_with(const std::string& text, const std::string& suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(const std::string& text, const std::string& prefix) { return text.compare(0, prefix.size(), prefix) == 0; }

} // namespace

GuardedKind guarded_kind(const std::string& key)
{
    const ConfigOptionDef* def = print_config_def.get(key);
    if (def == nullptr)
        return GuardedKind::None;
    if (key == "post_process")
        return GuardedKind::Script;
    if (key == "print_host" || key == "print_host_webui" || key == "host_type" || key == "bbl_use_printhost" ||
        key == "flashforge_serial_number" || key == "printer_agent" || starts_with(key, "printhost_"))
        return GuardedKind::Network;
    if (key == "plugins" || ends_with(key, "_plugin_config_overrides") || def->is_plugin_backed())
        return GuardedKind::Plugin;
    // The custom G-code fields. Their definitions do not set is_code (the settings tabs mark the fields they draw as
    // code), so their text type and their key's ending say it; "emit_machine_limits_to_gcode" and the like are not text.
    const bool text = def->type == coString || def->type == coStrings;
    if (def->is_code || (text && (ends_with(key, "_gcode") || ends_with(key, "_gcodes"))))
        return GuardedKind::Code;
    return GuardedKind::None;
}

const char* guarded_kind_name(GuardedKind kind)
{
    switch (kind) {
    case GuardedKind::Script: return "script";
    case GuardedKind::Network: return "network";
    case GuardedKind::Plugin: return "plugin";
    case GuardedKind::Code: return "gcode";
    case GuardedKind::None: break;
    }
    return "";
}

bool agent_may_write(const std::string& key, bool gcode_allowed)
{
    const GuardedKind kind = guarded_kind(key);
    return kind == GuardedKind::None || (kind == GuardedKind::Code && gcode_allowed);
}

}}} // namespace Slic3r::GUI::Mcp
