#include "HomePresetList.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Tab.hpp"
#include "format.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/TextInput.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <wx/colour.h>
#include <wx/defs.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/string.h>
#include <wx/textctrl.h>
#include <wx/timer.h>

namespace Slic3r {
namespace GUI {

namespace {

constexpr int REFRESH_MS = 600;

std::string first_text(const DynamicPrintConfig& config, const char* key)
{
    const auto* opt = config.option<ConfigOptionStrings>(key);
    return opt == nullptr || opt->values.empty() ? std::string() : opt->values.front();
}

double first_number(const DynamicPrintConfig& config, const char* key)
{
    const auto* opt = config.option<ConfigOptionFloats>(key);
    return opt == nullptr || opt->values.empty() ? 0.0 : opt->values.front();
}

std::string number_text(double value)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", value);
    return buf;
}

wxColour mix(const wxColour& a, const wxColour& b, double t)
{
    const auto channel = [t](unsigned char x, unsigned char y) { return static_cast<unsigned char>(x * (1.0 - t) + y * t); };
    return wxColour(channel(a.Red(), b.Red()), channel(a.Green(), b.Green()), channel(a.Blue(), b.Blue()));
}

// One preset of the list. The whole card, children included, reacts to the mouse as a single control.
class PresetCard : public wxPanel
{
public:
    PresetCard(wxWindow* parent, const wxColour& normal, const wxColour& hover, bool selected, std::function<void()> on_click)
        : wxPanel(parent), m_normal(normal), m_hover(hover), m_selected(selected), m_on_click(std::move(on_click))
    {
        SetBackgroundColour(normal);
        watch(this);
    }

    void watch(wxWindow* window)
    {
        window->Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) {
            set_hover(true);
            event.Skip();
        });
        window->Bind(wxEVT_LEAVE_WINDOW, [this, window](wxMouseEvent& event) {
            // Moving onto a child of the card leaves the window but not the card.
            const wxPoint point = ScreenToClient(window->ClientToScreen(event.GetPosition()));
            if (!GetClientRect().Contains(point))
                set_hover(false);
            event.Skip();
        });
        window->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) { m_on_click(); });
    }

private:
    void set_hover(bool on)
    {
        if (m_selected)
            return;
        SetBackgroundColour(on ? m_hover : m_normal);
        Refresh();
    }

    wxColour              m_normal;
    wxColour              m_hover;
    bool                  m_selected;
    std::function<void()> m_on_click;
};

struct CardData
{
    std::string name;
    std::string group;   // empty: no known material or vendor, listed last
    bool        user{false};
    wxString    title;
    wxString    detail;
    wxColour    swatch;  // invalid: none
};

CardData make_card(const Preset& preset, bool filament, bool modified)
{
    CardData card;
    card.name  = preset.name;
    card.user  = preset.is_user();
    card.title = from_u8(preset.name);

    std::vector<wxString> details;
    if (filament) {
        card.group = first_text(preset.config, "filament_type");
        details.emplace_back(from_u8(first_text(preset.config, "filament_vendor")));
        if (const double price = first_number(preset.config, "filament_cost"); price > 0.0)
            // TRN Price of a filament per kilogram, shown under its name. %1% is the price.
            details.emplace_back(format_wxstr(_L("%1% / kg"), number_text(price)));
        const std::string colour = first_text(preset.config, "default_filament_colour");
        if (!colour.empty())
            card.swatch = wxColour(from_u8(colour.front() == '#' ? colour : "#" + colour));
    } else {
        if (preset.vendor != nullptr)
            card.group = preset.vendor->name;
        if (const double nozzle = first_number(preset.config, "nozzle_diameter"); nozzle > 0.0)
            // TRN Nozzle diameter of a printer, shown under its name. %1% is the diameter in millimeters.
            details.emplace_back(format_wxstr(_L("%1% mm nozzle"), number_text(nozzle)));
    }
    if (modified)
        // TRN Shown under the name of a printer or filament whose settings have unsaved changes.
        details.emplace_back(_L("unsaved changes"));

    for (const wxString& part : details)
        if (!part.empty())
            card.detail += (card.detail.empty() ? wxString() : wxString::FromUTF8(" \xc2\xb7 ")) + part;
    return card;
}

} // namespace

HomePresetList::HomePresetList(wxWindow* parent) : wxPanel(parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* head = new wxBoxSizer(wxHORIZONTAL);
    m_title    = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_title->SetFont(wxGetApp().bold_font());
    m_count = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_count->SetFont(wxGetApp().normal_font());
    head->Add(m_title, 1, wxALIGN_CENTER_VERTICAL);
    head->Add(m_count, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(head, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

    m_search = new ::TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(-1, 28)));
    m_search->GetTextCtrl()->SetHint(_L("Search"));
    m_search->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& event) {
        rebuild(true);
        event.Skip();
    });
    sizer->Add(m_search, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    m_scroll = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    m_scroll->SetScrollRate(0, FromDIP(16));
    m_rows = new wxBoxSizer(wxVERTICAL);
    m_scroll->SetSizer(m_rows);
    sizer->Add(m_scroll, 1, wxEXPAND | wxTOP, FromDIP(6));

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    auto* save    = new ::Button(this, _L("Save"));
    save->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
    save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { save_or_delete(true); });
    m_delete = new ::Button(this, _L("Delete"));
    m_delete->SetStyle(ButtonStyle::Alert, ButtonType::Choice);
    m_delete->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { save_or_delete(false); });
    actions->Add(save, 1, wxEXPAND | wxRIGHT, FromDIP(8));
    actions->Add(m_delete, 1, wxEXPAND);
    sizer->Add(actions, 0, wxEXPAND | wxALL, FromDIP(12));

    SetSizer(sizer);
    SetMinSize(FromDIP(wxSize(320, -1)));

    m_timer.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (IsShownOnScreen())
            rebuild(false);
    }, m_timer.GetId());
}

void HomePresetList::show_type(Preset::Type type)
{
    if (m_type != type) {
        m_type = type;
        m_search->GetTextCtrl()->ChangeValue(wxEmptyString);
        m_title->SetLabel(type == Preset::TYPE_PRINTER ? _L("Printers") : _L("Filaments"));
    }
    rebuild(true);
    m_timer.Start(REFRESH_MS);
}

void HomePresetList::scroll_to_selected()
{
    if (m_selected_row == nullptr)
        return;
    int top = 0, step = 0;
    m_scroll->CalcUnscrolledPosition(0, m_selected_row->GetPosition().y, nullptr, &top);
    m_scroll->GetScrollPixelsPerUnit(nullptr, &step);
    const int margin = (m_scroll->GetClientSize().y - m_selected_row->GetSize().y) / 2;
    if (step > 0)
        m_scroll->Scroll(0, std::max(0, top - margin) / step);
}

void HomePresetList::pause()
{
    m_timer.Stop();
}

PresetCollection& HomePresetList::collection() const
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    return m_type == Preset::TYPE_PRINTER ? static_cast<PresetCollection&>(bundle->printers) : bundle->filaments;
}

bool HomePresetList::listed(const Preset& preset, const std::string& selected) const
{
    if (preset.is_default || !preset.is_visible)
        return false;
    // The vendors ship too many filaments to list; the user picks those in the sidebar.
    return preset.is_user() || preset.name == selected || m_type == Preset::TYPE_PRINTER;
}

// Everything the list draws, so an unchanged value means there is nothing to redraw.
std::string HomePresetList::signature() const
{
    const PresetCollection& presets  = collection();
    const std::string       selected = presets.get_edited_preset().name;
    std::string sig = selected + (presets.current_is_dirty() ? "*" : "") + (wxGetApp().dark_mode() ? "|dark|" : "|light|") +
                      std::to_string(FromDIP(100));
    for (const Preset& preset : presets.get_presets()) {
        if (!listed(preset, selected))
            continue;
        const Preset&  shown = preset.name == selected ? presets.get_edited_preset() : preset;
        const CardData card  = make_card(shown, m_type != Preset::TYPE_PRINTER, false);
        sig += "\n" + card.name + "\t" + card.group + "\t" + into_u8(card.detail);
        if (card.swatch.IsOk())
            sig += "\t" + into_u8(card.swatch.GetAsString(wxC2S_HTML_SYNTAX));
    }
    return sig;
}

void HomePresetList::rebuild(bool force)
{
    if (m_type == Preset::TYPE_INVALID || wxGetApp().preset_bundle == nullptr)
        return;
    std::string sig = signature();
    if (!force && sig == m_signature)
        return;
    m_signature = std::move(sig);

    const PresetCollection& presets  = collection();
    const Preset&           edited   = presets.get_edited_preset();
    const bool              filament = m_type != Preset::TYPE_PRINTER;
    const wxString          query    = m_search->GetTextCtrl()->GetValue().Lower();

    std::vector<CardData> cards;
    for (const Preset& preset : presets.get_presets()) {
        if (!listed(preset, edited.name))
            continue;
        const bool selected = preset.name == edited.name;
        CardData   card     = make_card(selected ? edited : preset, filament, selected && presets.current_is_dirty());
        if (query.empty() || (card.title + " " + card.detail + " " + from_u8(card.group)).Lower().Contains(query))
            cards.push_back(std::move(card));
    }
    std::sort(cards.begin(), cards.end(), [](const CardData& a, const CardData& b) {
        if (a.group.empty() != b.group.empty())
            return b.group.empty();
        if (a.group != b.group)
            return a.group < b.group;
        if (a.user != b.user)
            return a.user;
        return a.title.CmpNoCase(b.title) < 0;
    });

    const wxColour bg       = wxGetApp().get_window_default_clr();
    const wxColour text     = wxGetApp().get_label_clr_default();
    const wxColour muted    = mix(text, bg, 1.0 / 3.0);
    const wxColour accent(0, 150, 136);
    const wxColour card_bg  = mix(bg, text, wxGetApp().dark_mode() ? 0.08 : 0.04);
    const wxColour hover_bg = mix(bg, accent, 0.12);
    const wxColour selected_bg = mix(bg, accent, 0.24);

    Freeze();
    SetBackgroundColour(bg);
    m_scroll->SetBackgroundColour(bg);
    m_title->SetForegroundColour(text);
    m_count->SetForegroundColour(muted);
    m_count->SetLabel(std::to_string(cards.size()));

    const wxPoint scroll = m_scroll->GetViewStart();
    m_rows->Clear(true);
    m_selected_row = nullptr;
    const CardData* previous = nullptr;
    for (const CardData& card : cards) {
        if (previous == nullptr || previous->group != card.group) {
            auto* header = new wxStaticText(m_scroll, wxID_ANY, card.group.empty() ? _L("Other") : from_u8(card.group));
            header->SetFont(wxGetApp().bold_font());
            header->SetForegroundColour(muted);
            m_rows->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(14));
        }
        previous = &card;

        const bool selected  = card.name == edited.name;
        auto*      row       = new PresetCard(m_scroll, selected ? selected_bg : card_bg, hover_bg, selected,
                                              [this, name = card.name] { queue_pick(name); });
        auto*      row_sizer = new wxBoxSizer(wxHORIZONTAL);

        auto* bar = new wxPanel(row, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(3, -1)));
        bar->SetMinSize(FromDIP(wxSize(3, -1)));
        bar->SetBackgroundColour(selected ? accent : card_bg);
        row->watch(bar);
        row_sizer->Add(bar, 0, wxEXPAND);

        if (card.swatch.IsOk()) {
            auto* swatch = new wxPanel(row, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(14, 14)));
            swatch->SetMinSize(FromDIP(wxSize(14, 14)));
            swatch->SetBackgroundColour(card.swatch);
            row->watch(swatch);
            row_sizer->Add(swatch, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(10));
        }

        auto*      body     = new wxBoxSizer(wxVERTICAL);
        const auto add_line = [&](const wxString& label, const wxFont& font, const wxColour& colour) {
            auto* line = new wxStaticText(row, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
            // SetLabelText() keeps an ampersand of the preset name.
            line->SetLabelText(label);
            line->SetToolTip(label);
            line->SetFont(font);
            // Without a small minimum the row grows to the whole text and cuts it instead of ellipsizing.
            line->SetMinSize(wxSize(FromDIP(10), -1));
            line->SetForegroundColour(colour);
            row->watch(line);
            body->Add(line, 0, wxEXPAND);
        };
        add_line(card.title, wxGetApp().bold_font(), text);
        if (!card.detail.empty())
            add_line(card.detail, wxGetApp().normal_font(), muted);
        row_sizer->Add(body, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(10));

        row->SetSizer(row_sizer);
        if (selected)
            m_selected_row = row;
        m_rows->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(8));
    }
    if (cards.empty()) {
        auto* empty = new wxStaticText(m_scroll, wxID_ANY, _L("Nothing found"));
        empty->SetForegroundColour(muted);
        m_rows->Add(empty, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
    }

    m_delete->Enable(edited.can_overwrite());

    m_scroll->FitInside();
    m_scroll->Scroll(scroll);
    Layout();
    Thaw();
    Refresh();
}

// Selecting rebuilds the list and with it the clicked card, so it waits for the mouse event to end.
void HomePresetList::queue_pick(const std::string& name)
{
    if (std::exchange(m_pick_queued, true))
        return;
    CallAfter([this, name, type = m_type] {
        m_pick_queued = false;
        Tab* tab = wxGetApp().get_tab(type);
        if (!IsShown() || m_type != type || tab == nullptr || collection().get_edited_preset().name == name)
            return;
        // Selecting may ask about unsaved changes; the list must not be redrawn under that dialog.
        m_timer.Stop();
        if (type == Preset::TYPE_PRINTER)
            wxGetApp().preset_bundle->physical_printers.unselect_printer();
        tab->select_preset(name);
        if (IsShown())
            show_type(type);
    });
}

void HomePresetList::save_or_delete(bool save)
{
    Tab* tab = wxGetApp().get_tab(m_type);
    if (tab == nullptr)
        return;
    m_timer.Stop();
    if (save)
        tab->save_preset();
    else
        tab->delete_preset();
    if (IsShown())
        show_type(m_type);
}

} // namespace GUI
} // namespace Slic3r
