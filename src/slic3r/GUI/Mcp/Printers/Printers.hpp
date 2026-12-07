#pragma once

// The printers behind printer_device_list, printer_device_status, printer_device_send and printer_device_control.
//
// Two kinds of printer are known to the app:
//   - Bambu Lab printers from the device manager: LAN printers found by discovery (SSDP) and printers bound to the
//     user's cloud account. Status arrives over the connection of the printer selected in the Device tab only (one
//     LAN connection at a time), so the status of the others is the last one received, with its age.
//   - Host printers: printer presets with a print host (OctoPrint, Moonraker, PrusaLink...). Their status is asked
//     over HTTP when a tool wants it.
//
// What leaves the app: names, models, states, temperatures, filament trays. Never access codes, API keys, passwords,
// serial numbers, IP addresses or host names, or account data. A printer is named by an opaque id, "prn_<10 hex>"
// for a Bambu printer and "host_<10 hex>" for a host printer: a salted hash, whose salt is kept in
// <data_dir>/mcp/printer_salt and never leaves the app.
//
// Access is the person's: three Preferences switches, all off by default, whose checkboxes are hidden from
// automation and which preferences_set refuses (PreferenceOps.cpp):
//   mcp_printer_read              printer_device_list, printer_device_status
//   mcp_printer_send              printer_device_send, printer_device_control
//   mcp_printer_send_unattended   sends and stops go ahead without the confirmation window (SendConfirm.hpp), and
//                                 only while mcp_printer_send is on
//
// UI thread only, except where noted.

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
class MachineObject;
class Preset;
namespace GUI {
class ToolContext;
struct ToolResult;
namespace Mcp { namespace Printers {

// ---- access and ids (PrinterAccess.cpp) -------------------------------------------------------

inline constexpr const char* kPrefRead             = "mcp_printer_read";
inline constexpr const char* kPrefSend             = "mcp_printer_send";
inline constexpr const char* kPrefSendUnattended   = "mcp_printer_send_unattended";

bool read_allowed();
bool send_allowed();
// The person lets sends and stops through without asking: send_allowed() and its own switch.
bool send_unattended();
// Throw printer_access_disabled unless the switch is on.
void require_read();
void require_send();

// Ends the call with an error whose details carry `code` and `hint` beside `details`' own fields. Any thread.
[[noreturn]] void fail(const std::string& code, const std::string& message, const std::string& hint = {},
                       nlohmann::json details = nullptr);

// "prn_" / "host_" + 10 hex of a salted hash of `key`, stable across sessions of one data folder.
std::string make_id(const std::string& prefix, const std::string& key);

// Seconds a send or a stop waits for the person's answer.
constexpr int kConfirmTimeoutS = 300;

// ---- printers (PrinterRegistry.cpp) -----------------------------------------------------------

struct Tray
{
    std::string label;           // "A1".."D4" (AMS unit letter, slot number), "HT1".. for single-slot units, "ext", "ext2"
    int         tray_index{-1};  // the printer's global tray index (ams_id * 4 + slot; 254/255 external)
    std::string ams_id;
    std::string slot_id;
    bool        empty{true};
    std::string type;            // "PLA", "PETG"...
    std::string color;           // "#RRGGBB", "" unknown
    std::string color_raw;       // as the printer reports it ("RRGGBBAA"), for the print job's mapping
    std::string filament_id;     // the slicer's filament id ("GFA00"), may be empty
    int         remain{-1};      // percent, -1 unknown
};

struct Printer
{
    std::string id;
    std::string name;
    std::string kind;        // "bambu" or the host type: "octoprint", "moonraker", "prusalink"...
    std::string connection;  // bambu: "lan" or "cloud"; host printers: "host"
    std::string model;       // display name ("Bambu Lab A1") or the preset's printer model
    std::string model_id;    // bambu: printer_type ("N2S"); host: printer_model
    std::string dev_id;      // Bambu: the device id, which never leaves the app
    std::string preset_name; // host: the printer preset holding the host settings
    bool        status_supported{true};
};

// Every printer the app knows: Bambu printers first (by name), then host printers.
std::vector<Printer> all_printers();
// By id, or by exact name in any case. Fails with printer_not_found or ambiguous_printer.
Printer resolve(const std::string& ref);

// The machine object of a Bambu printer, or nullptr where the device manager forgot it. Never kept across calls.
MachineObject* machine(const Printer& printer);
// The host printer's preset (the edited copy for the selected one), or nullptr.
const Preset* host_preset(const Printer& printer);

// The state of a Bambu machine: "idle", "preparing", "printing", "paused", "finished", "failed", "offline",
// "unknown" (no status received yet).
std::string bambu_state(MachineObject* obj);
// Seconds since the last status report, or -1 when there was none.
double      bambu_status_age_s(MachineObject* obj);
// Connected, and reported status in the last 15 s.
bool        bambu_live(MachineObject* obj);
std::vector<Tray> bambu_trays(MachineObject* obj);
nlohmann::json    tray_json(const Tray& tray);

// How `printer` fits the selected printer preset, which the plate is sliced for: {compatible, selected_preset,
// reasons?, warnings?}. Model and nozzle diameter; an unknown value fails nothing.
nlohmann::json compatibility(const Printer& printer);

// id, name, kind, connection and model. No secrets.
nlohmann::json base_json(const Printer& printer);
// A Bambu printer's status: online, state, live, status_age_s, job, temperatures (`full`), nozzle, trays, errors.
nlohmann::json bambu_status_json(const Printer& printer, MachineObject* obj, bool full);

// ---- host printers over HTTP (HostClient.cpp) -------------------------------------------------

// A request to a print host. It is filled on the HTTP client's thread and read on any thread.
class HostRequest
{
public:
    bool           done() const;
    // {online, state, job?, temperatures?, errors?} or {online: false, state, error}; for a control, {ok, error?}.
    nlohmann::json result() const;
    void           complete(nlohmann::json result);

private:
    mutable std::mutex m_mutex;
    bool               m_done{false};
    nlohmann::json     m_result;
};

// Starts asking an OctoPrint or Moonraker host for its status and returns at once.
std::shared_ptr<HostRequest> host_status(const Printer& printer);
// Starts a pause, resume or stop ("pause", "resume", "stop") on an OctoPrint or Moonraker host and returns at once.
std::shared_ptr<HostRequest> host_control(const Printer& printer, const std::string& action);
// The last status a host answered, or null. Any thread.
nlohmann::json host_cached_status(const std::string& printer_id);

// ---- sending and control (PrintSend.cpp) ------------------------------------------------------

// The functions of printer_device_send and printer_device_control. Tool thread: they reach the UI through `ctx`.
ToolResult print_send(const nlohmann::json& args, ToolContext& ctx);
ToolResult printer_control(const nlohmann::json& args, ToolContext& ctx);

}} // namespace Mcp::Printers
} // namespace GUI
} // namespace Slic3r
