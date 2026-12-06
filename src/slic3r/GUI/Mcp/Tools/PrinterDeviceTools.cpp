// The printer_device commands of the place Printers and prints, which reach any printer the app knows rather than the
// one the Device tab is connected to: printer_device_list and printer_device_status read Bambu Lab printers (LAN and
// cloud) and print hosts (OctoPrint, Moonraker), printer_device_send sends one a sliced plate and
// printer_device_control pauses, resumes or stops its print. They are off until the person switches them on in
// Preferences, and every send and every stop waits for the person's answer in a confirmation window unless the person
// chose otherwise: Mcp/Printers/Printers.hpp says what leaves the app, Mcp/Printers/SendConfirm.hpp what the window
// does.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Mcp/Printers/Printers.hpp"
#include "slic3r/GUI/NativeCommands.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

using namespace Printers;

// Seconds printer_device_list and printer_device_status wait for print hosts to answer.
constexpr int kHostWaitS = 8;

// A host printer's entry: its id and names, with the status the host answered (or unknown).
json host_entry(const Printer& p, const json& status)
{
    json out = base_json(p);
    if (!p.status_supported) {
        out["online"]           = nullptr;
        out["state"]            = "unknown";
        out["status_supported"] = false;
        return out;
    }
    if (status.is_object()) {
        for (auto it = status.begin(); it != status.end(); ++it)
            out[it.key()] = it.value();
    } else {
        out["online"] = nullptr;
        out["state"]  = "unknown";
    }
    return out;
}

// Waits on the call's thread until every request answered, `seconds` passed or the call was cancelled.
void wait_for(ToolContext& ctx, const std::vector<std::shared_ptr<HostRequest>>& requests, int seconds)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (;;) {
        const bool all = std::all_of(requests.begin(), requests.end(), [](const std::shared_ptr<HostRequest>& r) { return r == nullptr || r->done(); });
        if (all || ctx.cancelled() || std::chrono::steady_clock::now() >= end)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

ToolResult device_list(const json& args, ToolContext& ctx)
{
    const bool                                probe = arg_bool(args, "probe_hosts", true);
    std::vector<Printer>                      printers;
    std::vector<std::shared_ptr<HostRequest>> probes;
    ctx.run_ui([&] {
        require_read();
        printers = all_printers();
        // Host printers are asked over HTTP; Bambu Lab printers report what the device manager holds.
        for (const Printer& p : printers)
            probes.push_back(p.kind != "bambu" && p.status_supported && probe ? host_status(p) : nullptr);
        return json();
    });
    wait_for(ctx, probes, kHostWaitS);
    json reply = ctx.run_ui([&] {
        json list = json::array();
        for (std::size_t i = 0; i < printers.size(); ++i) {
            const Printer& p = printers[i];
            json           entry;
            if (p.kind == "bambu") {
                entry = bambu_status_json(p, machine(p), false);
            } else {
                const std::shared_ptr<HostRequest>& req    = probes[i];
                json                                status = req != nullptr && req->done() ? req->result() : host_cached_status(p.id);
                if (req != nullptr && !req->done() && status.is_null())
                    status = {{"online", nullptr}, {"state", "unknown"}, {"error", "no answer yet"}};
                entry = host_entry(p, status);
                entry.erase("temperatures");
                entry.erase("job");
            }
            entry["compatibility"] = compatibility(p);
            list.push_back(std::move(entry));
        }
        json out{{"printers", std::move(list)}, {"selected_printer_preset", wxGetApp().preset_bundle->printers.get_selected_preset_name()}};
        if (printers.empty())
            out["note"] = "No printers are known: no Bambu Lab printer was found (LAN discovery or cloud account) and no printer "
                          "preset has a print host.";
        return out;
    });
    return ToolResult::ok(std::move(reply));
}

ToolResult device_status(const json& args, ToolContext& ctx)
{
    const int    wait_s = std::clamp(arg_int(args, "wait_s", 10), 0, 30);
    Printer      p;
    std::string  note;
    bool         wait_bambu = false;
    std::shared_ptr<HostRequest> request;
    json reply = ctx.run_ui([&]() -> json {
        require_read();
        p = resolve(arg_string(args, "printer"));
        if (p.kind != "bambu") {
            if (!p.status_supported) {
                json out             = host_entry(p, nullptr);
                out["compatibility"] = compatibility(p);
                out["note"]          = "Status is read from OctoPrint and Moonraker hosts only.";
                return out;
            }
            request = host_status(p);
            return nullptr;
        }
        MachineObject* obj = machine(p);
        if (obj == nullptr)
            fail("printer_not_found", "The app no longer knows printer \"" + p.name + "\".", "Call printer_device_list.");
        if (!obj->is_online() || bambu_live(obj))
            return nullptr;
        // Status reaches the app only from the printer selected in the Device tab: select this one, as a click there
        // would, and wait for its first report.
        if (DeviceManager* dev = wxGetApp().getDeviceManager(); dev != nullptr) {
            MachineObject* selected = dev->get_selected_machine();
            if (selected == nullptr || selected->get_dev_id() != p.dev_id) {
                if (!dev->set_selected_machine(p.dev_id)) {
                    note = "The app could not connect to this printer; the status shown is the last one received.";
                    return nullptr;
                }
                note = "Selected this printer in the Device tab to receive its status (the printer selected before was disconnected).";
            }
        }
        wait_bambu = true;
        return nullptr;
    });
    if (!reply.is_null())
        return ToolResult::ok(std::move(reply));

    if (request != nullptr) {
        wait_for(ctx, {request}, std::max(wait_s, kHostWaitS));
        const json status = request->done() ? request->result() :
                                              json{{"online", nullptr}, {"state", "unknown"}, {"error", "the host did not answer in time"}};
        return ToolResult::ok(ctx.run_ui([&] {
            json out             = host_entry(p, status);
            out["compatibility"] = compatibility(p);
            return out;
        }));
    }

    bool live = true;
    if (wait_bambu)
        live = !poll_until(
                    ctx,
                    [&p] {
                        MachineObject* o = machine(p);
                        return o != nullptr && bambu_live(o) ? json(true) : json();
                    },
                    std::chrono::seconds(wait_s), std::chrono::milliseconds(250))
                    .is_null();
    return ToolResult::ok(ctx.run_ui([&] {
        MachineObject* obj = machine(p);
        if (obj == nullptr)
            fail("printer_not_found", "The app no longer knows printer \"" + p.name + "\".", "Call printer_device_list.");
        json out             = bambu_status_json(p, obj, true);
        out["compatibility"] = compatibility(p);
        std::string text     = note;
        if (!live)
            text += std::string(text.empty() ? "" : " ") +
                    "No status arrived in time; the values shown are the last ones received (see status_age_s). Call again to wait longer.";
        if (!text.empty())
            out["note"] = text;
        return out;
    }));
}

json printer_prop() { return prop("string", "The printer's id from printer_device_list, or its exact name."); }

// A command that reads printers: not inline, so it can wait for them on the job's thread.
NativeCommand read_command(std::string name, std::string title, std::string description, json schema, CommandFn fn)
{
    NativeCommand d = NativeCommands::long_command(std::move(name), std::move(title), {}, std::move(schema), std::move(fn));
    d.description   = std::move(description);
    d.listed        = true;
    d.read_only     = true;
    d.idempotent    = true;
    d.guard         = GuardClass::Inspect;
    d.journal       = false;
    d.cancellable   = true;
    d.open_world    = true;
    return d;
}

// A command that makes a printer act: cancelling the call withdraws a request the person has not answered.
NativeCommand act_command(std::string name, std::string title, std::string description, json schema, CommandFn fn)
{
    NativeCommand d = mutate_tool(std::move(name), std::move(title), std::move(description), std::move(schema), std::move(fn));
    d.open_world    = true;
    d.cancellable   = true;
    return d;
}

} // namespace

void register_printer_device_tools(CommandCatalog& catalog)
{
    catalog.add(read_command(
        "printer_device_list", L("List the printers"),
        "List the printers the app knows: Bambu Lab printers (LAN discovery and the cloud account) and printer presets with a "
        "print host (OctoPrint, Moonraker, PrusaLink...). Needs the Preferences switch \"Allow AI agents to read printer "
        "status\", which is off by default and which only the person can switch on: refused `printer_access_disabled` "
        "otherwise. Reply: printers, each with `id` (opaque and stable; the other printer_device commands take it), name, "
        "kind (bambu or the host type), connection (lan, cloud or host), model, online, state (idle, preparing, printing, "
        "paused, finished, failed, error, offline, unknown), nozzle, filament trays (label A1..D4, HT1.., ext, ext2; type, "
        "color, remain_percent, empty) and compatibility with the selected printer preset ({compatible, reasons, warnings}); "
        "and `selected_printer_preset`. A Bambu Lab printer that is not the one selected in the Device tab shows its last "
        "status (status_age_s, null where none came): printer_device_status reads it live. Print hosts are asked over HTTP, "
        "for up to 8 seconds, unless probe_hosts is false. Access codes, serial numbers, addresses and account data never "
        "appear.",
        object_schema({{"probe_hosts", prop("boolean", "Ask OctoPrint and Moonraker hosts for their state. Default true; false gives "
                                                       "the last state they answered.")}}),
        device_list));

    catalog.add(read_command(
        "printer_device_status", L("Read a printer's status"),
        "Read one printer's status: online, state, job {name, percent, layer, remaining_s}, temperatures (nozzle and bed, "
        "current and target), nozzle, filament trays, errors (HMS codes with messages, print errors) and compatibility with "
        "the selected printer preset. Needs the Preferences switch \"Allow AI agents to read printer status\". A Bambu Lab "
        "printer reports its status only while it is the printer selected in the Device tab: the call selects it, as a click "
        "there does (which disconnects the LAN printer selected before), and waits up to wait_s for its first report; `live` "
        "says whether the values are current, and `note` says what the call did. Print hosts (OctoPrint, Moonraker) are "
        "asked over HTTP; other host types report state unknown. Refused: `printer_not_found` and `ambiguous_printer` for a "
        "printer that printer_device_list does not list, or lists twice under that name.",
        object_schema({{"printer", printer_prop()},
                       {"wait_s", json{{"type", "integer"},
                                       {"minimum", 0},
                                       {"maximum", 30},
                                       {"description", "Seconds to wait for a Bambu Lab printer's live status. Default 10."}}}},
                      {"printer"}),
        device_status));

    const json tray_item = object_schema({{"filament", json{{"type", "integer"},
                                                            {"minimum", 1},
                                                            {"maximum", 32},
                                                            {"description", "The project's filament, 1-based."}}},
                                          {"tray", prop("string", "The tray's label from printer_device_status: A1..D4, HT1.., ext or ext2.")}},
                                         {"filament", "tray"});
    json options = object_schema(
        {{"bed_leveling", enum_prop({"auto", "on", "off"}, "Bambu Lab printers. Default auto.")},
         {"flow_calibration", enum_prop({"auto", "on", "off"}, "Bambu Lab printers. Default auto.")},
         {"timelapse", prop("boolean", "Bambu Lab printers: record a timelapse. Default false.")},
         {"use_ams", prop("boolean", "Bambu Lab printers: false prints from the external spool. Default true.")},
         {"storage", enum_prop({"auto", "sdcard", "internal"}, "Bambu Lab printers: where the printer keeps the file. Default auto.")},
         {"start_print", prop("boolean", "Print hosts: start printing after the upload. Default true.")},
         {"file_name", prop("string", "Print hosts: the file's name on the host. Default <project>_plate_<n>.gcode.")}});
    options["description"] = "How the printer prints the plate.";
    catalog.add(act_command(
        "printer_device_send", L("Send a plate to a printer"),
        "Send a sliced plate to a printer that printer_device_list lists, once the person confirms it in a window of the app, "
        "which shows the plate's picture, the printer, the filament-to-tray mapping, the estimated time and the options; "
        "nothing is sent unless they press Send. Where the person also switched on \"Send print jobs without asking me\", no "
        "window opens and the plate is sent once the checks pass: send only what the person asked for. Needs the Preferences "
        "switch \"Allow AI agents to send print jobs\", which is off by default and which only the person can switch on: "
        "refused `printer_access_disabled` otherwise. Checked before asking, refused with nothing sent: `not_sliced` or "
        "`slice_stale` for a plate with no current slice (slice it with `plate_slice`), `busy_slicing`, `printer_offline`, "
        "`printer_status_unknown` for a Bambu Lab printer with no recent status (call printer_device_status first), "
        "`printer_busy`, `printer_incompatible` for a printer the plate was not sliced for, `tray_empty`, "
        "`filament_type_mismatch` for a tray with another material, `incomplete_mapping`, `tray_not_found`, "
        "`no_matching_tray`, `no_storage`, `post_processing_not_supported` and `rate_limited` while more requests wait for "
        "the person. Another color is only a warning, which the window shows. Bambu Lab printers: without ams_mapping the "
        "app matches the trays itself; with it, it names a tray for every filament the plate uses. Print hosts get the "
        "G-code and start it unless options.start_print is false. The call lasts until the person answers (5 minutes at "
        "most) and the file is sent, and replies with a job to wait on when it lasts longer than a call: the reply has "
        "outcome sent, or the error has outcome declined (the person said no: do not send it again unless they ask), "
        "timed_out, not_sent, failed or cancelled. `job_cancel` withdraws a request the person has not answered.",
        object_schema({{"plate", json{{"type", "integer"}, {"minimum", 0}, {"description", "Default: the current plate."}}},
                       {"printer", printer_prop()},
                       {"ams_mapping", array_prop(tray_item, "Bambu Lab printers: the tray that feeds each filament the plate uses. "
                                                             "Default: the app's own matching.")},
                       {"options", options}},
                      {"printer"}),
        Printers::print_send));

    catalog.add(act_command(
        "printer_device_control", L("Pause, resume or stop a printer's print"),
        "Pause, resume or stop the print running on a printer that printer_device_list lists. Needs the Preferences switch "
        "\"Allow AI agents to send print jobs\". pause and resume are sent at once and reply outcome sent: "
        "printer_device_status shows the effect. stop waits for the person's answer in a window of the app first, as "
        "printer_device_send does (not where sends go without asking), and replies outcome stopped, or an error with "
        "outcome declined, timed_out or cancelled; a stopped print cannot be resumed. Refused: `invalid_state` when a Bambu "
        "Lab printer cannot do it now (nothing printing, already paused...), `control_failed` when the printer or host "
        "refuses the command, `unsupported_printer` for a host other than OctoPrint or Moonraker.",
        object_schema({{"printer", printer_prop()}, {"action", enum_prop({"pause", "resume", "stop"}, "What to do with the print.")}},
                      {"printer", "action"}),
        Printers::printer_control));
}

}}} // namespace Slic3r::GUI::Mcp
