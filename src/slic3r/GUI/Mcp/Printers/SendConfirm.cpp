#include "SendConfirm.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <utility>

#include <wx/bitmap.h>
#include <wx/button.h>
#include <wx/colour.h>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/font.h>
#include <wx/image.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/string.h>
#include <wx/timer.h>
#include <wx/toplevel.h>

#include <boost/log/trivial.hpp>

#include "libslic3r/GCode/ThumbnailData.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Mcp/WindowNames.hpp"

namespace Slic3r { namespace GUI { namespace Mcp { namespace Printers {

namespace {

wxColour colour_of(const std::string& hex)
{
    wxColour c;
    if (hex.size() >= 7 && c.Set(wxString::FromUTF8(hex.substr(0, 7))))
        return c;
    return wxColour(128, 128, 128);
}

wxBitmap thumbnail_bitmap(const ThumbnailData* data, int max_side)
{
    if (data == nullptr || data->width == 0 || data->height == 0 ||
        data->pixels.size() < size_t(data->width) * data->height * 4)
        return wxNullBitmap;
    const int w = int(data->width), h = int(data->height);
    wxImage   image(w, h);
    image.InitAlpha();
    unsigned char* rgb   = image.GetData();
    unsigned char* alpha = image.GetAlpha();
    for (int y = 0; y < h; ++y) {
        // ThumbnailData rows run bottom-up (OpenGL read-back).
        const unsigned char* src = &data->pixels[size_t(h - 1 - y) * w * 4];
        for (int x = 0; x < w; ++x) {
            const size_t px = size_t(y) * w + x;
            rgb[px * 3 + 0] = src[x * 4 + 0];
            rgb[px * 3 + 1] = src[x * 4 + 1];
            rgb[px * 3 + 2] = src[x * 4 + 2];
            alpha[px]       = src[x * 4 + 3];
        }
    }
    const double scale = std::min(1.0, double(max_side) / double(std::max(w, h)));
    if (scale < 1.0)
        image.Rescale(std::max(1, int(w * scale)), std::max(1, int(h * scale)), wxIMAGE_QUALITY_HIGH);
    return wxBitmap(image);
}

wxWindow* swatch(wxWindow* parent, const std::string& hex)
{
    auto* p = new wxPanel(parent, wxID_ANY, wxDefaultPosition, parent->FromDIP(wxSize(16, 16)), wxBORDER_SIMPLE);
    p->SetBackgroundColour(colour_of(hex));
    return p;
}

class ConfirmDialog;
ConfirmDialog* g_open = nullptr;

class ConfirmDialog : public wxDialog
{
public:
    ConfirmDialog(const ConfirmRequest& request, std::function<void(ConfirmAnswer)> done)
        // No parent: the window stays visible while the main window is minimized, and the main window's modal
        // machinery does not know it.
        : wxDialog(nullptr,
                   wxID_ANY,
                   request.stop ? _L("OrcaSlicer: confirm stopping a print") : _L("OrcaSlicer: confirm print job"),
                   wxDefaultPosition,
                   wxDefaultSize,
                   wxDEFAULT_DIALOG_STYLE | wxSTAY_ON_TOP | wxDIALOG_NO_PARENT,
                   kHiddenFromAutomation)
        , m_done(std::move(done))
        , m_remaining(std::max(1, request.timeout_s))
        , m_stop(request.stop)
        , m_timer(this)
    {
        build(request);
        Bind(wxEVT_TIMER, &ConfirmDialog::on_tick, this);
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { answer(ConfirmAnswer::Declined); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
            if (e.GetKeyCode() == WXK_ESCAPE)
                answer(ConfirmAnswer::Declined);
            else
                e.Skip();
        });
        m_timer.Start(1000);
    }

    ~ConfirmDialog() override
    {
        m_timer.Stop();
        if (g_open == this)
            g_open = nullptr;
    }

    void answer(ConfirmAnswer a)
    {
        if (m_answered)
            return;
        m_answered = true;
        m_timer.Stop();
        BOOST_LOG_TRIVIAL(info) << "MCP: print confirmation answered: " << answer_name(a);
        if (g_open == this)
            g_open = nullptr;
        Hide();
        std::function<void(ConfirmAnswer)> done = std::move(m_done);
        Destroy(); // deferred by wx for top-level windows
        if (done)
            done(a);
    }

private:
    void build(const ConfirmRequest& r)
    {
        auto*     root = new wxBoxSizer(wxVERTICAL);
        const int gap  = FromDIP(10);

        auto* head = new wxStaticText(this, wxID_ANY,
                                      r.stop ? _L("An AI agent asks to stop the print on this printer.") :
                                               _L("An AI agent asks to send a print job to this printer."));
        wxFont bold = head->GetFont();
        bold.SetWeight(wxFONTWEIGHT_BOLD);
        bold.SetPointSize(bold.GetPointSize() + 1);
        head->SetFont(bold);
        root->Add(head, 0, wxALL, gap);

        auto* body = new wxBoxSizer(wxHORIZONTAL);
        if (wxBitmap bmp = thumbnail_bitmap(r.thumbnail.get(), FromDIP(200)); bmp.IsOk())
            body->Add(new wxStaticBitmap(this, wxID_ANY, bmp), 0, wxRIGHT | wxALIGN_TOP, gap);

        auto* info = new wxFlexGridSizer(2, FromDIP(4), FromDIP(12));
        auto  row  = [&](const wxString& label, const std::string& value, bool strong) {
            auto* v = new wxStaticText(this, wxID_ANY, wxString::FromUTF8(value));
            if (strong)
                v->SetFont(bold);
            info->Add(new wxStaticText(this, wxID_ANY, label));
            info->Add(v);
        };
        row(_L("Printer"), r.printer_name + (r.printer_model.empty() ? "" : "  (" + r.printer_model + ")"), true);
        if (!r.headline.empty())
            row(r.stop ? _L("Job") : _L("Plate"), r.headline, false);
        for (const auto& [label, value] : r.facts)
            row(wxString::FromUTF8(label), value, false);
        body->Add(info, 1, wxEXPAND);
        root->Add(body, 0, wxLEFT | wxRIGHT | wxEXPAND, gap);

        if (!r.rows.empty()) {
            root->Add(new wxStaticText(this, wxID_ANY, _L("Filament to printer tray:")), 0, wxLEFT | wxRIGHT | wxTOP, gap);
            auto* grid = new wxFlexGridSizer(6, FromDIP(4), FromDIP(6));
            for (const ConfirmRow& m : r.rows) {
                grid->Add(new wxStaticText(this, wxID_ANY, wxString::Format("%d", m.filament)), 0, wxALIGN_CENTER_VERTICAL);
                grid->Add(swatch(this, m.filament_color), 0, wxALIGN_CENTER_VERTICAL);
                grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8(m.filament_type + "  \xE2\x86\x92")), 0,
                          wxALIGN_CENTER_VERTICAL);
                grid->Add(swatch(this, m.tray_color), 0, wxALIGN_CENTER_VERTICAL);
                grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8(m.tray + "  " + m.tray_type)), 0, wxALIGN_CENTER_VERTICAL);
                // TRN Shown beside a filament whose color is not the color of the printer tray it prints from.
                auto* w = new wxStaticText(this, wxID_ANY, m.warn ? _L("Color differs") : wxString());
                if (m.warn)
                    w->SetForegroundColour(wxColour(200, 120, 0));
                grid->Add(w, 0, wxALIGN_CENTER_VERTICAL);
            }
            root->Add(grid, 0, wxLEFT | wxRIGHT | wxTOP, gap);
        }

        for (const std::string& warning : r.warnings) {
            auto* w = new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xE2\x9A\xA0 " + warning));
            w->SetForegroundColour(wxColour(200, 120, 0));
            w->Wrap(FromDIP(460));
            root->Add(w, 0, wxLEFT | wxRIGHT | wxTOP, gap);
        }

        m_countdown = new wxStaticText(this, wxID_ANY, wxEmptyString);
        root->Add(m_countdown, 0, wxALL, gap);
        update_countdown();

        auto* buttons = new wxBoxSizer(wxHORIZONTAL);
        buttons->AddStretchSpacer();
        // Cancel is the default button: Enter never sends.
        m_ok     = new wxButton(this, wxID_ANY, r.stop ? _L("Stop print") : _L("Send"));
        auto* no = new wxButton(this, wxID_ANY, _L("Cancel"));
        no->SetDefault();
        no->SetFocus();
        // A click meant for something else must not send: the button wakes up after a moment.
        m_ok->Disable();
        m_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer(ConfirmAnswer::Confirmed); });
        no->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer(ConfirmAnswer::Declined); });
        buttons->Add(m_ok, 0, wxRIGHT, gap);
        buttons->Add(no, 0);
        root->Add(buttons, 0, wxEXPAND | wxALL, gap);

        SetSizerAndFit(root);
        CentreOnScreen();
    }

    void update_countdown()
    {
        if (m_countdown == nullptr)
            return;
        const wxString format = m_stop ?
                                    // TRN The confirmation window for stopping a print closes on its own. %d:%02d is the time left, in minutes and seconds.
                                    _L("Closes without stopping in %d:%02d.") :
                                    // TRN The confirmation window for sending a print job closes on its own. %d:%02d is the time left, in minutes and seconds.
                                    _L("Closes without sending in %d:%02d.");
        m_countdown->SetLabel(wxString::Format(format, m_remaining / 60, m_remaining % 60));
    }

    void on_tick(wxTimerEvent&)
    {
        if (m_ok != nullptr && !m_ok->IsEnabled() && !m_answered)
            m_ok->Enable();
        --m_remaining;
        if (m_remaining <= 0) {
            answer(ConfirmAnswer::TimedOut);
            return;
        }
        update_countdown();
    }

    std::function<void(ConfirmAnswer)> m_done;
    int                                m_remaining;
    bool                               m_answered{false};
    bool                               m_stop{false};
    wxTimer                            m_timer;
    wxStaticText*                      m_countdown{nullptr};
    wxButton*                          m_ok{nullptr};
};

} // namespace

void ask_confirmation(ConfirmRequest request, std::function<void(ConfirmAnswer)> done)
{
    auto* dlg = new ConfirmDialog(request, std::move(done));
    g_open    = dlg;
    dlg->Show();
    dlg->Raise();
    dlg->RequestUserAttention(wxUSER_ATTENTION_ERROR);
}

bool confirmation_open() { return g_open != nullptr; }

void cancel_confirmation()
{
    if (g_open != nullptr)
        g_open->answer(ConfirmAnswer::Withdrawn);
}

const char* answer_name(ConfirmAnswer answer)
{
    switch (answer) {
    case ConfirmAnswer::Confirmed: return "confirmed";
    case ConfirmAnswer::Declined: return "declined";
    case ConfirmAnswer::TimedOut: return "timed_out";
    case ConfirmAnswer::Withdrawn: return "withdrawn";
    }
    return "declined";
}

}}}} // namespace Slic3r::GUI::Mcp::Printers
