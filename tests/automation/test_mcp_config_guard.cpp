#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/Mcp/McpConfigGuard.hpp"

#include <string>

using namespace Slic3r::GUI::Mcp;

TEST_CASE("the settings an agent may not write are sorted by kind", "[Mcp]")
{
    CHECK(guarded_kind("post_process") == GuardedKind::Script);
    CHECK(guarded_kind("print_host") == GuardedKind::Network);
    CHECK(guarded_kind("printhost_apikey") == GuardedKind::Network);
    CHECK(guarded_kind("host_type") == GuardedKind::Network);
    CHECK(guarded_kind("printer_agent") == GuardedKind::Network);
    CHECK(guarded_kind("machine_start_gcode") == GuardedKind::Code);
    CHECK(guarded_kind("layer_change_gcode") == GuardedKind::Code);
    // A switch whose key ends like a G-code field's is not G-code text.
    CHECK(guarded_kind("emit_machine_limits_to_gcode") == GuardedKind::None);
    CHECK(guarded_kind("wall_loops") == GuardedKind::None);
    // A key the print config does not know is left to the caller, which refuses it as unknown.
    CHECK(guarded_kind("no_such_setting_gcode") == GuardedKind::None);

    CHECK(std::string(guarded_kind_name(GuardedKind::Script)) == "script");
    CHECK(std::string(guarded_kind_name(GuardedKind::Network)) == "network");
    CHECK(std::string(guarded_kind_name(GuardedKind::Plugin)) == "plugin");
    CHECK(std::string(guarded_kind_name(GuardedKind::Code)) == "gcode");
    CHECK(std::string(guarded_kind_name(GuardedKind::None)).empty());
}

TEST_CASE("an agent writes G-code text only while the user allows it, and scripts and the print host never", "[Mcp]")
{
    for (const bool gcode_allowed : {false, true}) {
        CAPTURE(gcode_allowed);
        CHECK(agent_may_write("wall_loops", gcode_allowed));
        CHECK_FALSE(agent_may_write("post_process", gcode_allowed));
        CHECK_FALSE(agent_may_write("print_host", gcode_allowed));
        CHECK_FALSE(agent_may_write("printhost_apikey", gcode_allowed));
        CHECK(agent_may_write("machine_start_gcode", gcode_allowed) == gcode_allowed);
    }
}
