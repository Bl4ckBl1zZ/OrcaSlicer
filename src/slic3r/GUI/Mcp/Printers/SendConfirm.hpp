#pragma once

// The window that asks the person before an AI agent's print job is sent, or a print is stopped.
//
// It is out of reach of automation:
//   - It is named kHiddenFromAutomation (Mcp/WindowNames.hpp), so widget_list, the dialog tools, auto-answer rules,
//     screenshots and Action Replay never see or operate it.
//   - It is modeless (Show, not ShowModal), so the modal dialog tracking never holds a tool call on it.
//   - The answer is the person's click (Send or Stop print, Cancel, closing the window) or the timeout. The agent can
//     only withdraw its own request, by cancelling the call, which closes the window without sending.
//
// UI thread only.

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
struct ThumbnailData;
namespace GUI { namespace Mcp { namespace Printers {

struct ConfirmRow
{
    int         filament{0}; // 1-based
    std::string filament_type;
    std::string filament_color; // "#RRGGBB"
    std::string tray;           // "A1", "ext"
    std::string tray_type;
    std::string tray_color; // "#RRGGBB"
    bool        warn{false}; // the colors differ
};

struct ConfirmRequest
{
    bool                                             stop{false}; // false: send a print job; true: stop a running print
    std::string                                      printer_name;
    std::string                                      printer_model;
    std::string                                      headline; // the plate or the job, in the person's language
    std::shared_ptr<ThumbnailData>                   thumbnail; // may be null
    std::vector<ConfirmRow>                          rows;
    std::vector<std::pair<std::string, std::string>> facts; // label, value; translated
    std::vector<std::string>                         warnings;
    int                                              timeout_s{300};
};

// Withdrawn: the agent cancelled the call while the window was open.
enum class ConfirmAnswer { Confirmed, Declined, TimedOut, Withdrawn };

// Shows the window and returns. `done` is called once, on the UI thread, with the answer, after the window is
// hidden. One window is open at a time: callers queue.
void        ask_confirmation(ConfirmRequest request, std::function<void(ConfirmAnswer)> done);
bool        confirmation_open();
// Closes the open window, answering Withdrawn. Does nothing when none is open.
void        cancel_confirmation();
const char* answer_name(ConfirmAnswer answer);

}}} // namespace GUI::Mcp::Printers
} // namespace Slic3r
