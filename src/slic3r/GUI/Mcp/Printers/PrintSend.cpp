// printer_device_send and printer_device_control: the only MCP code that makes a printer do something.
//
// Every send and every stop goes through the person's confirmation window (SendConfirm.hpp), unless they switched on
// mcp_printer_send_unattended: then the request counts as confirmed without a window, every other step unchanged.
// A send:
//   1. checks, on the UI thread: the switch is on, the plate is sliced and current, the printer is known, compatible,
//      online and idle, and the filament mapping is valid; a failure ends the call and nothing happens;
//   2. writes the file to send to a private temporary file, so what the person confirms is what is sent, whatever
//      happens to the scene meanwhile;
//   3. waits for its turn (one window at a time, at most kMaxQueued behind it), then for the answer: Send, Cancel or
//      closing the window, or the timeout;
//   4. only after Send, and after checking again that the printer is online and idle, transfers the file.
// The call blocks on its tool thread until the outcome; the core answers a client with a job envelope once the call
// outlives its budget. Cancelling the call (job_cancel) withdraws a request the person has not answered.

#include "Printers.hpp"
#include "SendConfirm.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>

#include <wx/event.h>
#include <wx/string.h>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Format/ProjectStrategy.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/format.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevMapping.h"
#include "slic3r/GUI/DeviceCore/DevStorage.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/BoostThreadWorker.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Jobs/PlaterWorker.hpp"
#include "slic3r/GUI/Jobs/PrintJob.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/ASCIIFolding.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/PrintHost.hpp"

namespace Slic3r { namespace GUI { namespace Mcp { namespace Printers {

using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

constexpr int kMaxQueued = 3; // requests waiting behind the one being confirmed

PresetBundle& bundle() { return *wxGetApp().preset_bundle; }

std::string upper(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// Ends the call: `summary` (what was asked) with its outcome, and the error's code and hint. Any thread.
[[noreturn]] void fail_outcome(const json& summary, const std::string& outcome, const std::string& code, const std::string& message,
                               const std::string& hint = {})
{
    json details       = summary.is_object() ? summary : json::object();
    details["outcome"] = outcome;
    fail(code, message, hint, std::move(details));
}

// ---- temporary files and transfers --------------------------------------------------------------

// The files a request sends, removed once neither the request nor its transfer needs them.
struct TempFiles
{
    std::vector<fs::path> paths;
    TempFiles()                            = default;
    TempFiles(const TempFiles&)            = delete;
    TempFiles& operator=(const TempFiles&) = delete;
    ~TempFiles()
    {
        for (const fs::path& p : paths) {
            boost::system::error_code ec;
            fs::remove(p, ec);
        }
    }
};

// A transfer under way: filled by whoever runs it (UI thread, a worker or the HTTP client's thread), read by the tool
// thread.
class Transfer
{
public:
    void finish(bool ok, std::string message)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_done)
            return;
        m_done    = true;
        m_ok      = ok;
        m_message = std::move(message);
    }
    // A stop on a print host: the transfer ends with the host's answer.
    void await_host(std::shared_ptr<HostRequest> request)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_host = std::move(request);
    }
    // Whether it ended, and how.
    bool result(bool& ok, std::string& message)
    {
        std::shared_ptr<HostRequest> host;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            host = m_host;
        }
        if (host != nullptr && host->done()) {
            const json r = host->result();
            finish(r.value("ok", false), r.value("error", std::string()));
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        ok      = m_ok;
        message = m_message;
        return m_done;
    }

private:
    std::mutex                   m_mutex;
    bool                         m_done{false};
    bool                         m_ok{false};
    std::string                  m_message;
    std::shared_ptr<HostRequest> m_host;
};

// ---- requests and the confirmation queue --------------------------------------------------------

enum class State { Queued, Asking, Withdrawn, Declined, TimedOut, NotSent, Confirmed };

struct Request
{
    std::string                                           action; // "send" or "stop"
    Printer                                               printer;
    ConfirmRequest                                        confirm;
    json                                                  summary = json::object(); // what was asked, for the reply
    std::function<json()>                                 recheck; // UI thread: {code, message, hint?} or null
    std::function<void(const std::shared_ptr<Transfer>&)> start;   // UI thread: starts the transfer
    std::shared_ptr<TempFiles>                            files = std::make_shared<TempFiles>();
    std::shared_ptr<HostRequest>                          probe; // a host printer's state, asked before queueing

    // Moves a request that is still open to `to`. False when it was settled already.
    bool settle(State to, json why = nullptr)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (state != State::Queued && state != State::Asking)
            return false;
        state   = to;
        problem = std::move(why);
        return true;
    }
    bool open()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return state == State::Queued || state == State::Asking;
    }

    std::mutex                mutex;
    State                     state{State::Queued};
    json                      problem; // NotSent: {code, message, hint?}
    std::shared_ptr<Transfer> transfer; // Confirmed: set once it started
};

// UI thread only.
std::deque<std::shared_ptr<Request>> g_waiting;
std::shared_ptr<Request>             g_asking;

void pump();

State state_of(ConfirmAnswer answer)
{
    switch (answer) {
    case ConfirmAnswer::Confirmed: return State::Confirmed;
    case ConfirmAnswer::TimedOut: return State::TimedOut;
    case ConfirmAnswer::Withdrawn: return State::Withdrawn;
    case ConfirmAnswer::Declined: break;
    }
    return State::Declined;
}

void on_answer(const std::shared_ptr<Request>& r, ConfirmAnswer answer, bool unattended)
{
    if (g_asking == r)
        g_asking = nullptr;
    BOOST_LOG_TRIVIAL(info) << "MCP printer " << r->action << " for " << r->printer.id << ": " << answer_name(answer)
                            << (unattended ? " (unattended)" : "");
    if (r->settle(state_of(answer)) && answer == ConfirmAnswer::Confirmed) {
        json problem = r->recheck ? r->recheck() : json();
        if (!problem.is_null()) {
            std::lock_guard<std::mutex> lock(r->mutex);
            r->state   = State::NotSent;
            r->problem = std::move(problem);
        } else {
            auto transfer = std::make_shared<Transfer>();
            {
                std::lock_guard<std::mutex> lock(r->mutex);
                r->transfer = transfer;
            }
            try {
                r->start(transfer);
            } catch (const std::exception& e) {
                transfer->finish(false, e.what());
            }
        }
    }
    // The next request shows its window after this event handler returns.
    wxGetApp().CallAfter([] { pump(); });
}

void pump()
{
    if (g_asking != nullptr || confirmation_open())
        return;
    while (!g_waiting.empty()) {
        std::shared_ptr<Request> r = g_waiting.front();
        g_waiting.pop_front();
        if (!r->open())
            continue;
        // The printer may have changed while this request waited for an earlier one.
        if (json problem = r->recheck ? r->recheck() : json(); !problem.is_null()) {
            r->settle(State::NotSent, std::move(problem));
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            r->state = State::Asking;
        }
        g_asking = r;
        if (send_unattended()) {
            // The person chose not to be asked. Answered in a later event, as the window would be.
            wxGetApp().CallAfter([r] { on_answer(r, ConfirmAnswer::Confirmed, true); });
            return;
        }
        ask_confirmation(r->confirm, [r](ConfirmAnswer a) { on_answer(r, a, false); });
        return;
    }
}

// UI thread.
void check_capacity()
{
    const int waiting = int(g_waiting.size()) + (g_asking != nullptr ? 1 : 0);
    if (waiting > kMaxQueued)
        fail("rate_limited", "Too many printer requests wait for the user (" + std::to_string(waiting) + ").",
             "Wait until the user answers the open request, then try again.");
}

// UI thread.
void enqueue(const std::shared_ptr<Request>& r)
{
    check_capacity();
    g_waiting.push_back(r);
    pump();
}

// Tool thread: withdraws a request the person has not answered. Nothing is sent once this returns true.
bool withdraw(ToolContext& ctx, const std::shared_ptr<Request>& r)
{
    if (!r->settle(State::Withdrawn))
        return false;
    try {
        ctx.observe_ui([r] {
            g_waiting.erase(std::remove(g_waiting.begin(), g_waiting.end(), r), g_waiting.end());
            if (g_asking == r && confirmation_open())
                cancel_confirmation();
            return json();
        });
    } catch (const ToolFailure&) {
        // The window, if open, stays until the person answers it; the answer no longer counts.
    }
    return true;
}

// Tool thread: waits for the answer and, after a confirmation, for the transfer; returns the reply or fails with the
// outcome.
ToolResult await(ToolContext& ctx, const std::shared_ptr<Request>& r, const std::string& done_outcome, const std::string& done_message)
{
    const bool stop = r->action == "stop";
    for (;;) {
        State                     state;
        json                      problem;
        std::shared_ptr<Transfer> transfer;
        {
            std::lock_guard<std::mutex> lock(r->mutex);
            state    = r->state;
            problem  = r->problem;
            transfer = r->transfer;
        }
        switch (state) {
        case State::NotSent:
            fail_outcome(r->summary, "not_sent", problem.value("code", std::string("printer_busy")), problem.value("message", std::string()),
                         problem.value("hint", std::string()));
        case State::Declined:
            fail_outcome(r->summary, "declined", "declined",
                         stop ? "The user declined: the print was not stopped." : "The user declined: nothing was sent.",
                         "Do not ask again unless the user asks you to.");
        case State::TimedOut:
            fail_outcome(r->summary, "timed_out", "timed_out",
                         stop ? "Nobody answered the confirmation window in time: the print was not stopped." :
                                "Nobody answered the confirmation window in time: nothing was sent.",
                         "Ask the user whether they want it, then call again while they are at the computer.");
        case State::Withdrawn:
            fail_outcome(r->summary, "cancelled", "cancelled",
                         stop ? "The call was cancelled before the user answered: the print was not stopped." :
                                "The call was cancelled before the user answered: nothing was sent.");
        case State::Confirmed:
            if (transfer != nullptr) {
                bool        ok = false;
                std::string message;
                if (transfer->result(ok, message)) {
                    if (!ok)
                        fail_outcome(r->summary, "failed", stop ? "control_failed" : "send_failed",
                                     (stop ? "Stopping failed: " : "Sending failed: ") + (message.empty() ? std::string("unknown error") : message),
                                     stop ? "Check the printer with printer_device_status." :
                                            "Check the printer in the Device tab; the user may need to enter its access code again.");
                    json reply       = r->summary;
                    reply["outcome"] = done_outcome;
                    reply["message"] = message.empty() ? done_message : message;
                    return ToolResult::ok(std::move(reply));
                }
            }
            break;
        case State::Queued:
        case State::Asking: break;
        }
        if (ctx.cancelled()) {
            if (withdraw(ctx, r))
                continue;
            if (state == State::Confirmed)
                fail_outcome(r->summary, "unknown", "cancelled",
                             "The call was cancelled after the user confirmed; the transfer had started and may still complete.",
                             "Check the printer with printer_device_status.");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// ---- the plate -----------------------------------------------------------------------------------

// The plate a call names, 0-based, or the current one. UI thread.
int plate_index(const json& args)
{
    PartPlateList& plates = ui_plater().get_partplate_list();
    const int      count  = plates.get_plate_count();
    const int      idx    = arg_int(args, "plate", plates.get_curr_plate_index());
    if (idx < 0 || idx >= count)
        fail("invalid_argument", no_such_plate(idx, count), "plate_list lists the plates.");
    return idx;
}

PartPlate& plate_at(int idx) { return *ui_plater().get_partplate_list().get_plate(idx); }

void require_current_slice(int idx)
{
    const std::string n = std::to_string(idx);
    if (ui_plater().is_background_process_slicing())
        fail("busy_slicing", "A slice is running.", "Wait until it ends, then send.");
    PartPlate& plate = plate_at(idx);
    if (!plate.is_slice_result_valid())
        fail("not_sliced", "Plate " + n + " has no current slice result: it was not sliced, or it changed after it was sliced.",
             "Slice the plate (plate_slice), then send.");
    if (!plate.is_slice_result_ready_for_print())
        fail("not_sliced", "Plate " + n + " has nothing to print.", "Put an object on the plate and slice it, then send.");
    const std::string gcode = plate.get_tmp_gcode_path();
    if (!plate.is_valid_gcode_file() || gcode.empty() || !fs::exists(gcode))
        fail("slice_stale", "The sliced G-code of plate " + n + " is not available.", "Slice the plate again, then send.");
}

struct UsedFilament
{
    int         index{0}; // 0-based slot of the project
    std::string type;
    std::string color_rgba; // "#RRGGBBAA"
    std::string color;      // "#RRGGBB"
    std::string filament_id;
    std::string brand;
};

std::vector<UsedFilament> plate_filaments(int idx)
{
    std::vector<UsedFilament> out;
    PresetBundle&             pb = bundle();
    for (int one_based : plate_at(idx).get_used_filaments()) {
        const int i = one_based - 1;
        if (i < 0 || i >= int(pb.filament_presets.size()))
            continue;
        UsedFilament f;
        f.index = i;
        if (const Preset* preset = pb.filaments.find_preset(pb.filament_presets[size_t(i)], false); preset != nullptr) {
            std::string display;
            f.type        = const_cast<Preset*>(preset)->config.get_filament_type(display);
            f.filament_id = preset->filament_id;
            if (const auto* vendor = dynamic_cast<const ConfigOptionStrings*>(preset->config.option("filament_vendor"));
                vendor != nullptr && !vendor->values.empty())
                f.brand = vendor->values.front();
        }
        std::string colour = upper(pb.project_config.opt_string("filament_colour", static_cast<unsigned int>(i)));
        if (colour.empty() || colour[0] != '#')
            colour = "#" + colour;
        if (colour.size() == 7)
            colour += "FF";
        f.color_rgba = colour.size() == 9 ? colour : "#808080FF";
        f.color      = f.color_rgba.substr(0, 7);
        out.push_back(std::move(f));
    }
    return out;
}

double colour_distance(const std::string& a, const std::string& b)
{
    auto rgb = [](const std::string& c, int k) {
        try {
            return std::stoi(c.substr(1 + 2 * k, 2), nullptr, 16);
        } catch (...) {
            return 0;
        }
    };
    if (a.size() < 7 || b.size() < 7)
        return 0.;
    double d = 0.;
    for (int k = 0; k < 3; ++k)
        d += std::pow(double(rgb(a, k) - rgb(b, k)), 2.);
    return std::sqrt(d);
}

// ---- filament to tray mapping (Bambu) -------------------------------------------------------------

struct Mapped
{
    UsedFilament f;
    Tray         tray;
    bool         color_warn{false};
};

std::string norm_type(std::string t)
{
    t = upper(t);
    // "PLA Basic" and "PLA" are the same material for the printer.
    if (const auto sp = t.find(' '); sp != std::string::npos)
        t = t.substr(0, sp);
    return t;
}

std::vector<Mapped> map_filaments(MachineObject* obj, const std::vector<UsedFilament>& used, const json& mapping_arg, bool use_ams,
                                  json& warnings)
{
    const std::vector<Tray> trays    = bambu_trays(obj);
    auto                    by_label = [&trays](const std::string& label) -> const Tray* {
        for (const Tray& t : trays)
            if (upper(t.label) == upper(label))
                return &t;
        return nullptr;
    };
    auto by_ids = [&trays](const std::string& ams_id, const std::string& slot_id) -> const Tray* {
        for (const Tray& t : trays)
            if (t.ams_id == ams_id && t.slot_id == slot_id)
                return &t;
        return nullptr;
    };
    json tray_list = json::array();
    for (const Tray& t : trays)
        tray_list.push_back(tray_json(t));

    std::vector<Mapped> out;
    if (mapping_arg.is_array()) {
        std::map<int, std::string> wanted; // 1-based filament -> tray label
        for (const json& m : mapping_arg)
            wanted[arg_int(m, "filament", 0)] = arg_string(m, "tray");
        json used_numbers = json::array();
        for (const UsedFilament& f : used)
            used_numbers.push_back(f.index + 1);
        for (const auto& [filament, label] : wanted) {
            const bool on_plate = std::any_of(used.begin(), used.end(), [filament = filament](const UsedFilament& f) { return f.index + 1 == filament; });
            if (!on_plate)
                fail("invalid_argument", "ams_mapping: filament " + std::to_string(filament) + " is not used on this plate.",
                     "Map only the filaments the plate uses.", {{"used_filaments", used_numbers}});
        }
        for (const UsedFilament& f : used) {
            const auto it = wanted.find(f.index + 1);
            if (it == wanted.end())
                fail("incomplete_mapping", "ams_mapping gives no tray for filament " + std::to_string(f.index + 1) + " (" + f.type + ").",
                     "Map every filament the plate uses, or leave ams_mapping out.", {{"trays", tray_list}});
            const Tray* t = by_label(it->second);
            if (t == nullptr)
                fail("tray_not_found", "The printer has no tray \"" + it->second + "\".", "Use a tray label from printer_device_status.",
                     {{"trays", tray_list}});
            out.push_back(Mapped{f, *t});
        }
    } else if (!use_ams || !obj->HasAms()) {
        const Tray* ext = by_label("ext");
        if (ext == nullptr)
            fail("tray_not_found", "The printer reports no external spool holder.",
                 "Call printer_device_status and map the trays with ams_mapping.");
        for (const UsedFilament& f : used)
            out.push_back(Mapped{f, *ext});
    } else {
        // The app's own matching: the type first, then the nearest color.
        std::vector<FilamentInfo> filaments, result;
        for (const UsedFilament& f : used) {
            FilamentInfo info;
            info.id          = f.index;
            info.type        = f.type;
            info.color       = f.color_rgba;
            info.filament_id = f.filament_id;
            info.brand       = f.brand;
            filaments.push_back(info);
        }
        const int rc = DevMappingUtil::ams_filament_mapping(obj, filaments, result, {false, true, false, false});
        if (rc != 0 || result.size() != used.size())
            fail("no_matching_tray", "The printer's trays could not be matched to the plate's filaments.",
                 "Map the trays with ams_mapping (printer_device_status lists them).", {{"trays", tray_list}});
        for (size_t k = 0; k < used.size(); ++k) {
            const FilamentInfo& r = result[k];
            const Tray*         t = r.tray_id < 0 ? nullptr : by_ids(r.ams_id, r.slot_id);
            if (t == nullptr)
                fail("no_matching_tray",
                     "No tray of the printer holds " + used[k].type + " for filament " + std::to_string(used[k].index + 1) + ".",
                     "Load the filament, or map the trays with ams_mapping.", {{"trays", tray_list}});
            out.push_back(Mapped{used[k], *t});
        }
    }

    // An empty tray and another material are refused; another color is a warning.
    for (Mapped& m : out) {
        if (m.tray.empty)
            fail("tray_empty", "Tray " + m.tray.label + " (for filament " + std::to_string(m.f.index + 1) + ") is empty.",
                 "Map a loaded tray, or ask the user to load " + m.f.type + ".", {{"trays", tray_list}});
        if (!m.f.type.empty() && norm_type(m.f.type) != norm_type(m.tray.type))
            fail("filament_type_mismatch",
                 "Filament " + std::to_string(m.f.index + 1) + " is " + m.f.type + " but tray " + m.tray.label + " holds " + m.tray.type + ".",
                 "Map a tray with " + m.f.type + ", or change the plate's filament and slice again.", {{"trays", tray_list}});
        if (!m.tray.color.empty() && colour_distance(m.f.color, m.tray.color) > 60.) {
            m.color_warn = true;
            warnings.push_back("filament " + std::to_string(m.f.index + 1) + " is " + m.f.color + " on the plate but tray " + m.tray.label +
                               " holds " + m.tray.color);
        }
    }
    return out;
}

// The three mapping strings of a print job, built as SelectMachineDialog::get_ams_mapping_result() builds them: one
// entry per filament slot of the project.
void mapping_strings(const std::vector<Mapped>& mapped, int plate_idx, std::string& v0, std::string& v1, std::string& info)
{
    json                   a0 = json::array(), a1 = json::array(), ai = json::array();
    const std::vector<int> filament_maps = plate_at(plate_idx).get_filament_maps();
    for (int i = 0; i < int(bundle().filament_presets.size()); ++i) {
        int  tray_id = -1;
        json item_v1{{"ams_id", 0xff}, {"slot_id", 0xff}};
        json item{{"ams", tray_id}, {"targetColor", ""}, {"filamentId", ""}, {"filamentType", ""}};
        for (const Mapped& m : mapped) {
            if (m.f.index != i)
                continue;
            tray_id              = m.tray.tray_index;
            item["ams"]          = tray_id;
            item["filamentType"] = m.f.type;
            item["filamentId"]   = m.f.filament_id;
            if (i < int(filament_maps.size()))
                item["nozzleId"] = filament_maps[size_t(i)] == 2 ? 0 : 1; // CloudTaskNozzleId
            item["sourceColor"] = m.f.color_rgba;
            item["targetColor"] = m.tray.color_raw;
            if (tray_id == VIRTUAL_TRAY_MAIN_ID || tray_id == VIRTUAL_TRAY_DEPUTY_ID)
                tray_id = -1;
            try {
                item_v1["ams_id"]  = std::stoi(m.tray.ams_id);
                item_v1["slot_id"] = std::stoi(m.tray.slot_id);
            } catch (...) {
                item_v1["ams_id"]  = VIRTUAL_TRAY_MAIN_ID;
                item_v1["slot_id"] = VIRTUAL_TRAY_MAIN_ID;
            }
        }
        a0.push_back(tray_id);
        a1.push_back(item_v1);
        ai.push_back(item);
    }
    v0   = a0.dump();
    v1   = a1.dump();
    info = ai.dump();
}

// ---- Bambu transfer: the app's own PrintJob, observed ---------------------------------------------

struct Observed
{
    std::mutex  mutex;
    std::string status;
    std::string error;
    bool        lan_check_failed{false};
};

class ObservedPrintJob : public Job
{
public:
    ObservedPrintJob(std::shared_ptr<PrintJob> job, std::shared_ptr<Transfer> transfer, std::shared_ptr<TempFiles> files,
                     std::shared_ptr<Observed> seen)
        : m_job(std::move(job)), m_transfer(std::move(transfer)), m_files(std::move(files)), m_seen(std::move(seen))
    {}

    void process(Ctl& ctl) override
    {
        // Passes the job's calls on, and keeps its last status and the error it would show.
        struct Spy : Ctl
        {
            Ctl&                      inner;
            std::shared_ptr<Observed> seen;
            Spy(Ctl& c, std::shared_ptr<Observed> s) : inner(c), seen(std::move(s)) {}
            void update_status(int, const std::string& msg) override
            {
                std::lock_guard<std::mutex> lock(seen->mutex);
                if (!msg.empty())
                    seen->status = msg;
            }
            bool was_canceled() const override { return inner.was_canceled(); }
            void clear_percent() override {}
            void show_error_info(const std::string& msg, int, const std::string&, const std::string&) override
            {
                std::lock_guard<std::mutex> lock(seen->mutex);
                seen->error = msg;
            }
            std::future<void> call_on_main_thread(std::function<void()> fn) override { return inner.call_on_main_thread(std::move(fn)); }
        } spy{ctl, m_seen};
        m_job->process(spy);
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override
    {
        m_job->finalize(canceled, eptr);
        std::string error;
        if (eptr) {
            try {
                std::rethrow_exception(eptr);
            } catch (const std::exception& e) {
                error = e.what();
            } catch (...) {
                error = "unknown error";
            }
            eptr = nullptr;
        }
        std::string status, shown;
        bool        lan_failed = false;
        {
            std::lock_guard<std::mutex> lock(m_seen->mutex);
            status     = m_seen->status;
            shown      = m_seen->error;
            lan_failed = m_seen->lan_check_failed;
        }
        const bool ok = !canceled && error.empty() && shown.empty() && !lan_failed && m_job->is_finished();
        BOOST_LOG_TRIVIAL(info) << "MCP printer send: " << (ok ? "sent" : "failed");
        if (ok)
            m_transfer->finish(true, "The printer accepted the job.");
        else
            m_transfer->finish(false, canceled          ? "the transfer was cancelled" :
                                      !error.empty()    ? error :
                                      !shown.empty()    ? shown :
                                      lan_failed        ? "the printer did not accept the LAN upload (check its access code)" :
                                                          status);
        m_files.reset();
    }

private:
    std::shared_ptr<PrintJob>  m_job;
    std::shared_ptr<Transfer>  m_transfer;
    std::shared_ptr<TempFiles> m_files;
    std::shared_ptr<Observed>  m_seen;
};

Worker& send_worker()
{
    // Made once and kept for the life of the app: its thread waits idle between sends.
    static Worker* worker = new PlaterWorker<BoostThreadWorker>(wxGetApp().plater(), nullptr, "mcp_print_send");
    return *worker;
}

// An event type nothing listens to, so a finished send does not switch the window to the Device tab.
const wxEventType EVT_MCP_SEND_DONE = wxNewEventType();

struct BambuOptions
{
    std::string bed_leveling{"auto"};
    std::string flow_calibration{"auto"};
    bool        timelapse{false};
    bool        use_ams{true};
    std::string storage{"auto"};
};

struct BambuSend
{
    int                 plate_idx{0};
    fs::path            file_3mf;
    fs::path            config_3mf;
    std::string         project_name;
    std::vector<Mapped> mapped;
    BambuOptions        opt;
};

// UI thread.
void bambu_transfer(const Printer& printer, const BambuSend& s, const std::shared_ptr<TempFiles>& files,
                    const std::shared_ptr<Transfer>& transfer)
{
    MachineObject* obj = machine(printer);
    if (obj == nullptr) {
        transfer->finish(false, "the printer disappeared before the job was sent");
        return;
    }
    auto job                     = std::make_shared<PrintJob>(printer.dev_id);
    job->m_dev_ip                = obj->get_dev_ip();
    job->m_ftp_folder            = obj->get_ftp_folder();
    job->m_access_code           = obj->get_access_code();
    job->m_local_use_ssl_for_ftp = obj->local_use_ssl_for_ftp;
    job->m_local_use_ssl         = obj->local_use_ssl;
    job->connection_type         = obj->connection_type();
    job->cloud_print_only        = obj->is_support_cloud_print_only;
    job->m_print_type            = "from_normal";
    job->set_project_name(s.project_name);
    mapping_strings(s.mapped, s.plate_idx, job->task_ams_mapping, job->task_ams_mapping2, job->task_ams_mapping_info);

    job->sdcard_state      = obj->GetStorage()->get_sdcard_state();
    const bool abnormal_ok = wxGetApp().app_config->get("allow_abnormal_storage") == "true";
    job->has_sdcard        = job->sdcard_state == DevStorage::SdcardState::HAS_SDCARD_NORMAL ||
                      (abnormal_ok && job->sdcard_state == DevStorage::SdcardState::HAS_SDCARD_ABNORMAL);
    job->could_emmc_print = s.opt.storage == "sdcard" ? false : obj->can_use_emmc_print();
    if (s.opt.storage == "internal")
        job->has_sdcard = false;

    const bool timelapse = s.opt.timelapse && obj->is_support_timelapse;
    const int  pa_mode   = obj->is_support_pa_mode ? 0 : -1;
    auto       as_int    = [](const std::string& v) { return v == "off" ? 0 : v == "on" ? 1 : 2; };
    // "pc": what SelectMachineDialog passes (MachineBedTypeString[0]); the printer takes the plate type from the 3mf.
    job->set_print_config("pc", s.opt.bed_leveling == "on", s.opt.flow_calibration == "on", false, timelapse, true, false,
                          as_int(s.opt.bed_leveling), obj->is_support_flow_calibration ? as_int(s.opt.flow_calibration) : 0, 0, pa_mode);
    bool any_ams = false, any_ext = false;
    for (const Mapped& m : s.mapped)
        (m.tray.tray_index == VIRTUAL_TRAY_MAIN_ID || m.tray.tray_index == VIRTUAL_TRAY_DEPUTY_ID ? any_ext : any_ams) = true;
    job->task_use_ams = obj->HasAms() && s.opt.use_ams && (any_ams || !any_ext);

    // The files are the request's own copies, not the plater's: the scene may have changed since the person saw it.
    job->job_data.is_from_plater    = false;
    job->job_data.plate_idx         = s.plate_idx;
    job->job_data._3mf_path         = s.file_3mf;
    job->job_data._3mf_config_path  = s.config_3mf;
    job->plate_data.is_valid        = true;
    job->plate_data.plate_count     = ui_plater().get_partplate_list().get_plate_count();
    job->plate_data.cur_plate_index = s.plate_idx + 1;
    job->plate_data.bed_type        = plate_at(s.plate_idx).get_bed_type(true);
    job->set_print_job_finished_event(EVT_MCP_SEND_DONE);

    auto seen = std::make_shared<Observed>();
    job->on_check_ip_address_fail([seen] {
        std::lock_guard<std::mutex> lock(seen->mutex);
        seen->lan_check_failed = true;
    });
    // Queued, not replaced: replace_job would cancel a transfer the person confirmed earlier.
    queue_job(send_worker(), std::make_shared<ObservedPrintJob>(job, transfer, files, seen));
}

// ---- host transfer: PrintHost::upload on a thread of its own --------------------------------------

struct HostSend
{
    DynamicPrintConfig host_config;
    fs::path           source;
    std::string        upload_name;
    bool               start{true};
    bool               use_3mf{false};
    int                plate_idx{0};
};

void host_transfer(HostSend s, std::shared_ptr<TempFiles> files, std::shared_ptr<Transfer> transfer)
{
    std::thread([s = std::move(s), files = std::move(files), transfer = std::move(transfer)]() mutable {
        std::unique_ptr<PrintHost> host(PrintHost::get_print_host(&s.host_config));
        bool                       ok = false;
        std::string                error;
        if (host == nullptr) {
            error = "this printer's host type cannot receive uploads";
        } else {
            PrintHostUpload data;
            data.use_3mf     = s.use_3mf;
            data.source_path = s.source;
            data.upload_path = s.upload_name;
            data.post_action = s.start ? PrintHostPostUploadAction::StartPrint : PrintHostPostUploadAction::None;
            if (s.use_3mf)
                data.extended_info["plateindex"] = std::to_string(s.plate_idx + 1);
            try {
                ok = host->upload(
                    std::move(data), [](Http::Progress, bool& cancel) { cancel = false; },
                    [&error](wxString msg) { error = msg.ToUTF8().data(); }, [](wxString, wxString) {});
            } catch (const std::exception& e) {
                error = e.what();
                ok    = false;
            }
        }
        // Never pass on the host names or addresses that curl's messages hold.
        const std::string address = s.host_config.has("print_host") ? s.host_config.opt_string("print_host") : std::string();
        for (const std::string& secret : {address, Http::get_host_from_url(address)})
            if (!secret.empty())
                for (size_t pos; (pos = error.find(secret)) != std::string::npos;)
                    error.replace(pos, secret.size(), "<printer host>");
        BOOST_LOG_TRIVIAL(info) << "MCP printer send to a host: " << (ok ? "sent" : "failed");
        if (ok)
            transfer->finish(true, s.start ? "Uploaded; the host was asked to start printing." : "Uploaded; not started.");
        else
            transfer->finish(false, error.empty() ? "the upload failed" : error);
        files.reset();
    }).detach();
}

// ---- pieces of the confirmation window -----------------------------------------------------------

std::shared_ptr<ThumbnailData> plate_thumbnail(int idx)
{
    PartPlate& plate = plate_at(idx);
    if (!plate.thumbnail_data.is_valid())
        return nullptr;
    auto copy = std::make_shared<ThumbnailData>();
    copy->set(plate.thumbnail_data.width, plate.thumbnail_data.height);
    copy->pixels = plate.thumbnail_data.pixels;
    return copy;
}

std::string project_name()
{
    const std::string name = ui_plater().get_project_name().ToUTF8().data();
    return name.empty() ? "Untitled" : name;
}

// The plate's estimated time, in the window and the reply.
void add_plate_facts(ConfirmRequest& confirm, json& summary, int idx)
{
    const GCodeProcessorResult* result = plate_at(idx).get_slice_result();
    if (result == nullptr)
        return;
    const float seconds = result->print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
    if (seconds <= 0.f)
        return;
    confirm.facts.emplace_back(_u8L("Estimated time"), get_time_dhms(seconds));
    summary["time_s"] = std::lround(seconds);
}

json printer_problem(MachineObject* obj)
{
    if (obj == nullptr)
        return {{"code", "printer_offline"}, {"message", "The printer is no longer known to the app."}};
    if (!obj->is_online())
        return {{"code", "printer_offline"}, {"message", "The printer is offline."}, {"hint", "Ask the user to switch it on or check its network."}};
    const std::string state = bambu_state(obj);
    if (state != "idle" && state != "finished" && state != "failed")
        return {{"code", "printer_busy"},
                {"message", "The printer is " + state + "."},
                {"hint", "Wait until it is idle (printer_device_status), then send."}};
    return nullptr;
}

std::string options_text(const json& o)
{
    std::string s;
    for (auto it = o.begin(); it != o.end(); ++it)
        s += (s.empty() ? "" : ", ") + it.key() + ": " + (it->is_string() ? it->get<std::string>() : it->dump());
    return s;
}

std::string stem()
{
    return "send_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

fs::path send_dir()
{
    const fs::path            dir = fs::path(data_dir()) / "mcp" / "send";
    boost::system::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

void export_plate(const fs::path& file, SaveStrategy strategy, int idx, const std::string& what)
{
    if (ui_plater().export_3mf(file, strategy, idx) < 0 || !fs::exists(file))
        fail("send_failed", "Writing the " + what + " failed.", "Slice the plate again, then send.");
}

// UI thread: the checks and files of a send to a Bambu Lab printer.
void prepare_bambu(Request& r, const json& args, int plate_idx, json& warnings)
{
    const Printer& printer = r.printer;
    MachineObject* obj     = machine(printer);
    if (obj == nullptr || !obj->is_online())
        fail("printer_offline", "Printer \"" + printer.name + "\" is offline.", "Ask the user to switch it on or check its network.");
    if (!bambu_live(obj))
        fail("printer_status_unknown", "There is no recent status from printer \"" + printer.name + "\".",
             "Call printer_device_status for it first (it connects and waits for the status), then send.");
    if (json problem = printer_problem(obj); !problem.is_null())
        fail(problem.value("code", std::string()), problem.value("message", std::string()), problem.value("hint", std::string()),
             bambu_status_json(printer, obj, false));
    if (DevExtderSystem* ext = obj->GetExtderSystem(); ext != nullptr && ext->GetTotalExtderCount() > 1)
        fail("unsupported_printer", "Sending to printers with two nozzles is not supported by printer_device_send.",
             "Ask the user to send it from the window (Print plate).");

    const json   o = args.value("options", json::object());
    BambuOptions opt;
    opt.bed_leveling     = arg_string(o, "bed_leveling", "auto");
    opt.flow_calibration = arg_string(o, "flow_calibration", "auto");
    opt.timelapse        = arg_bool(o, "timelapse", false);
    opt.use_ams          = arg_bool(o, "use_ams", true);
    opt.storage          = arg_string(o, "storage", "auto");
    if (opt.timelapse && !obj->is_support_timelapse) {
        warnings.push_back("this printer does not record timelapses; timelapse is off");
        opt.timelapse = false;
    }
    if (opt.flow_calibration != "off" && !obj->is_support_flow_calibration && o.contains("flow_calibration"))
        warnings.push_back("this printer has no flow calibration; the option is ignored");
    const DevStorage::SdcardState sd = obj->GetStorage()->get_sdcard_state();
    const bool abnormal_ok = sd == DevStorage::SdcardState::HAS_SDCARD_ABNORMAL && wxGetApp().app_config->get("allow_abnormal_storage") == "true";
    if (opt.storage == "sdcard" && sd != DevStorage::SdcardState::HAS_SDCARD_NORMAL)
        fail("no_storage", "The printer has no usable SD card.", "Use storage \"auto\" or ask the user to insert a card.");
    if (opt.storage == "internal" && !obj->can_use_emmc_print())
        fail("no_storage", "The printer cannot print from internal storage.", "Use storage \"auto\" or \"sdcard\".");
    if (obj->is_lan_mode_printer() && opt.storage == "auto" && !obj->can_use_emmc_print() && sd != DevStorage::SdcardState::HAS_SDCARD_NORMAL &&
        !abnormal_ok)
        fail("no_storage", "A LAN print needs a storage card in the printer, and this printer reports none usable.",
             "Ask the user to insert an SD card.");

    const std::vector<UsedFilament> used = plate_filaments(plate_idx);
    if (used.empty())
        fail("not_sliced", "Plate " + std::to_string(plate_idx) + " uses no filament.", "Slice the plate first.");
    std::vector<Mapped> mapped = map_filaments(obj, used, args.value("ams_mapping", json()), opt.use_ams, warnings);
    json                mapping_json = json::array();
    for (const Mapped& m : mapped) {
        r.confirm.rows.push_back(ConfirmRow{m.f.index + 1, m.f.type, m.f.color, m.tray.label, m.tray.type, m.tray.color, m.color_warn});
        mapping_json.push_back({{"filament", m.f.index + 1},
                                {"filament_type", m.f.type},
                                {"filament_color", m.f.color},
                                {"tray", m.tray.label},
                                {"tray_type", m.tray.type},
                                {"tray_color", m.tray.color},
                                {"color_matches", !m.color_warn}});
    }
    const json options{{"bed_leveling", opt.bed_leveling},
                       {"flow_calibration", opt.flow_calibration},
                       {"timelapse", opt.timelapse},
                       {"use_ams", opt.use_ams},
                       {"storage", opt.storage}};
    r.summary["ams_mapping"] = mapping_json;
    r.summary["options"]     = options;
    r.confirm.facts.emplace_back(_u8L("Connection"), printer.connection == "lan" ? "LAN" : "Bambu cloud");
    r.confirm.facts.emplace_back(_u8L("Options"), options_text(options));

    BambuSend s;
    s.plate_idx    = plate_idx;
    s.project_name = project_name();
    s.mapped       = std::move(mapped);
    s.opt          = opt;
    const fs::path dir   = send_dir();
    const std::string st = stem();
    s.file_3mf           = dir / (st + ".gcode.3mf");
    s.config_3mf         = dir / (st + ".config.3mf");
    r.files->paths       = {s.file_3mf, s.config_3mf};
    export_plate(s.file_3mf, SaveStrategy::Silence | SaveStrategy::SkipModel | SaveStrategy::WithGcode | SaveStrategy::SkipAuxiliary,
                 plate_idx, "print file");
    if (!obj->is_lan_mode_printer())
        export_plate(s.config_3mf, SaveStrategy::Silence | SaveStrategy::SkipModel | SaveStrategy::WithSliceInfo | SaveStrategy::SkipAuxiliary,
                     plate_idx, "print configuration");

    r.recheck = [printer] { return printer_problem(machine(printer)); };
    r.start   = [printer, s, files = r.files](const std::shared_ptr<Transfer>& transfer) { bambu_transfer(printer, s, files, transfer); };
}

// UI thread: the checks and file of a send to a print host.
void prepare_host(Request& r, const json& args, int plate_idx)
{
    const Printer& printer = r.printer;
    const Preset*  preset  = host_preset(printer);
    if (preset == nullptr)
        fail("printer_not_found", "The printer preset of \"" + printer.name + "\" is gone.", "Call printer_device_list.");
    if (args.contains("ams_mapping"))
        fail("invalid_argument", "ams_mapping is for Bambu Lab printers only.", "Leave it out for this printer.");
    const DynamicPrintConfig& pc = bundle().prints.get_edited_preset().config;
    if (const auto* scripts = pc.option<ConfigOptionStrings>("post_process"); scripts != nullptr && !scripts->values.empty())
        fail("post_processing_not_supported",
             "The process preset has post-processing scripts, which printer_device_send does not run, so the file would differ from "
             "what the window's Send uploads.",
             "Ask the user to send it from the window, or to remove the scripts.");

    const json  o       = args.value("options", json::object());
    HostSend    s;
    s.start             = arg_bool(o, "start_print", true);
    s.use_3mf           = preset->config.has("use_3mf") && preset->config.opt_bool("use_3mf");
    s.plate_idx         = plate_idx;
    s.host_config       = preset->config;
    std::string name    = arg_string(o, "file_name");
    if (name.find_first_of("/\\:*?\"<>|") != std::string::npos)
        fail("invalid_argument", "options.file_name must be a plain file name.", "Leave out folders and special characters.");
    if (name.empty())
        name = fold_utf8_to_ascii(project_name()) + "_plate_" + std::to_string(plate_idx + 1);
    const std::string ext = s.use_3mf ? ".gcode.3mf" : ".gcode";
    if (name.size() < ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
        name += ext;
    s.upload_name = name;

    s.source       = send_dir() / (stem() + ext);
    r.files->paths = {s.source};
    if (s.use_3mf) {
        export_plate(s.source, SaveStrategy::Silence | SaveStrategy::SkipModel | SaveStrategy::WithGcode | SaveStrategy::SkipAuxiliary,
                     plate_idx, "print file");
    } else {
        std::string error;
        if (copy_file(plate_at(plate_idx).get_tmp_gcode_path(), s.source.string(), error, false) != CopyFileResult::SUCCESS)
            fail("send_failed", "Copying the G-code failed: " + error, "Slice the plate again, then send.");
    }
    const json options{{"start_print", s.start}, {"file_name", name}};
    r.summary["options"] = options;
    r.confirm.facts.emplace_back(_u8L("Connection"), printer.kind);
    r.confirm.facts.emplace_back(_u8L("File"), name);
    r.confirm.facts.emplace_back(_u8L("After the upload"), s.start ? _u8L("Start printing") : _u8L("Do not start"));

    r.recheck = [id = printer.id]() -> json {
        // Not asked again, which would make the person wait: the answer before the window counts.
        const json cached = host_cached_status(id);
        if (cached.is_object() && cached.contains("online") && cached["online"].is_boolean() && !cached["online"].get<bool>())
            return {{"code", "printer_offline"}, {"message", "The printer host stopped answering."}};
        return nullptr;
    };
    r.start = [s, files = r.files](const std::shared_ptr<Transfer>& transfer) { host_transfer(s, files, transfer); };
    r.probe = host_status(printer);
}

// Tool thread: waits up to 8 s for the host's state and refuses a host that is off or busy.
void check_host_state(ToolContext& ctx, Request& r, json& warnings)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!r.probe->done() && std::chrono::steady_clock::now() < end && !ctx.cancelled())
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (ctx.cancelled())
        fail_outcome(r.summary, "cancelled", "cancelled", "The call was cancelled: nothing was sent.");
    if (!r.probe->done())
        fail("printer_offline", "Printer \"" + r.printer.name + "\" did not answer in time.", "Ask the user to check that the printer host is on.");
    const json st      = r.probe->result();
    const bool unknown = !st.contains("online") || !st["online"].is_boolean();
    if ((!unknown && !st["online"].get<bool>()) || st.value("state", std::string()) == "offline")
        fail("printer_offline", "Printer \"" + r.printer.name + "\" is not reachable: " + st.value("error", std::string("no answer")) + ".",
             "Ask the user to check that the printer host is on.", st);
    const std::string state = st.value("state", std::string("unknown"));
    if (state == "printing" || state == "paused" || state == "error")
        fail("printer_busy", "Printer \"" + r.printer.name + "\" is " + state + ".",
             "Wait until it is idle (printer_device_status), then send.", st);
    if (unknown) {
        warnings.push_back("OrcaSlicer cannot read the state of this printer host; make sure it is idle and ready before sending");
        r.confirm.warnings.push_back(_u8L("OrcaSlicer cannot read the state of this printer. Make sure it is idle and ready."));
    }
}

} // namespace

// ---- printer_device_send ------------------------------------------------------------------------------

ToolResult print_send(const json& args, ToolContext& ctx)
{
    auto r    = std::make_shared<Request>();
    r->action = "send";
    json warnings = json::array();

    ctx.run_ui([&] {
        require_send();
        const int plate_idx = plate_index(args);
        r->printer          = resolve(arg_string(args, "printer"));
        require_current_slice(plate_idx);
        const json compat = compatibility(r->printer);
        if (!compat.value("compatible", false)) {
            const json        reasons = compat.value("reasons", json::array());
            const std::string why     = !reasons.empty() && reasons.front().is_string() ? reasons.front().get<std::string>() : "the model differs";
            fail("printer_incompatible", "Plate " + std::to_string(plate_idx) + " is sliced for a different printer: " + why + ".",
                 "Select a printer preset that matches this printer, slice again, then send.", compat);
        }
        check_capacity();
        for (const json& w : compat.value("warnings", json::array()))
            warnings.push_back(w);
        if (!compat.value("warnings", json::array()).empty())
            r->confirm.warnings.push_back(_u8L("The plate is sliced for another printer model that this printer can print."));

        r->confirm.printer_name  = r->printer.name;
        r->confirm.printer_model = r->printer.model;
        // TRN The plate of the project a print job sends. %1% is the plate's number, %2% the project's name.
        r->confirm.headline  = Slic3r::format(_u8L("Plate %1% of \"%2%\""), plate_idx + 1, project_name());
        r->confirm.thumbnail = plate_thumbnail(plate_idx);
        r->confirm.timeout_s = kConfirmTimeoutS;
        r->summary           = {{"printer", base_json(r->printer)}, {"plate", plate_idx}};
        add_plate_facts(r->confirm, r->summary, plate_idx);

        if (r->printer.kind == "bambu")
            prepare_bambu(*r, args, plate_idx, warnings);
        else
            prepare_host(*r, args, plate_idx);
        return json();
    });

    if (r->probe != nullptr)
        check_host_state(ctx, *r, warnings);
    r->summary["warnings"] = warnings;
    BOOST_LOG_TRIVIAL(info) << "MCP printer send to " << r->printer.id << " requested, plate " << r->summary.value("plate", -1);

    ctx.run_ui([&r] {
        enqueue(r);
        return json();
    });
    return await(ctx, r, "sent", "The printer accepted the job.");
}

// ---- printer_device_control ---------------------------------------------------------------------------

ToolResult printer_control(const json& args, ToolContext& ctx)
{
    const std::string action = arg_string(args, "action");
    if (action != "pause" && action != "resume" && action != "stop")
        fail("invalid_argument", "action must be pause, resume or stop.");
    auto              r      = std::make_shared<Request>();
    r->action                = "stop";

    // pause and resume go at once; a stop is queued for the person's answer.
    const json now = ctx.run_ui([&]() -> json {
        require_send();
        r->printer           = resolve(arg_string(args, "printer"));
        const Printer& p     = r->printer;
        if (p.kind == "bambu") {
            MachineObject* obj = machine(p);
            if (obj == nullptr || !obj->is_online())
                fail("printer_offline", "Printer \"" + p.name + "\" is offline.", "Ask the user to check it.");
            if (!bambu_live(obj))
                fail("printer_status_unknown", "There is no recent status from printer \"" + p.name + "\".", "Call printer_device_status first.");
            const bool possible = action == "pause" ? obj->can_pause() : action == "resume" ? obj->can_resume() : obj->can_abort();
            if (!possible)
                fail("invalid_state", "Printer \"" + p.name + "\" cannot " + action + " now: it is " + bambu_state(obj) + ".",
                     "Check printer_device_status.", bambu_status_json(p, obj, false));
            if (action == "resume" && obj->resume_only_at_printer())
                fail("invalid_state", "This print resumes only at the printer.", "Ask the user to resume it there.");
            if (action != "stop") {
                const int rc = action == "pause" ? obj->command_task_pause() : obj->command_task_resume();
                BOOST_LOG_TRIVIAL(info) << "MCP printer " << action << " for " << p.id << ": " << rc;
                if (rc != 0)
                    fail("control_failed", "The printer did not take the " + action + " command (code " + std::to_string(rc) + ").", "Try again.");
                return {{"printer", base_json(p)},
                        {"action", action},
                        {"outcome", "sent"},
                        {"note", "Command sent; printer_device_status shows the result once the printer reports."}};
            }
        } else if (!p.status_supported) {
            fail("unsupported_printer", "printer_device_control supports OctoPrint and Moonraker hosts only.",
                 "Ask the user to control the print at the printer.");
        } else if (action != "stop") {
            r->probe = host_control(p, action);
            BOOST_LOG_TRIVIAL(info) << "MCP printer " << action << " for " << p.id << " sent to the host";
            return json();
        }

        // stop: the person confirms it, as a send.
        check_capacity();
        r->confirm.stop          = true;
        r->confirm.printer_name  = p.name;
        r->confirm.printer_model = p.model;
        r->confirm.timeout_s     = kConfirmTimeoutS;
        r->summary               = {{"printer", base_json(p)}, {"action", "stop"}};
        if (p.kind == "bambu") {
            MachineObject* obj   = machine(p);
            r->confirm.headline  = obj->subtask_name;
            r->confirm.facts.emplace_back(_u8L("Progress"), std::to_string(obj->mc_print_percent) + " %");
            r->recheck = [p]() -> json {
                MachineObject* o = machine(p);
                if (o == nullptr || !o->is_online() || !o->can_abort())
                    return {{"code", "invalid_state"}, {"message", "The print is no longer running."}};
                return nullptr;
            };
            r->start = [p](const std::shared_ptr<Transfer>& transfer) {
                MachineObject* o  = machine(p);
                const int      rc = o != nullptr ? o->command_task_abort() : -1;
                BOOST_LOG_TRIVIAL(info) << "MCP printer stop for " << p.id << ": " << rc;
                transfer->finish(rc == 0, rc == 0 ? std::string() : "the printer did not take the stop command");
            };
        } else {
            r->start = [p](const std::shared_ptr<Transfer>& transfer) { transfer->await_host(host_control(p, "stop")); };
        }
        enqueue(r);
        return json();
    });

    if (!now.is_null())
        return ToolResult::ok(now);

    if (action != "stop") {
        // A pause or resume on a print host: its answer, within 15 s.
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!r->probe->done() && std::chrono::steady_clock::now() < end && !ctx.cancelled())
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!r->probe->done())
            fail("control_failed", "The printer host did not answer the " + action + " command in time.", "Check printer_device_status.");
        const json answer = r->probe->result();
        if (!answer.value("ok", false))
            fail("control_failed", "The printer host did not take the " + action + " command: " + answer.value("error", std::string()) + ".",
                 "Check printer_device_status.");
        return ToolResult::ok({{"printer", base_json(r->printer)}, {"action", action}, {"outcome", "sent"}});
    }
    return await(ctx, r, "stopped", "The print was stopped.");
}

}}}} // namespace Slic3r::GUI::Mcp::Printers
