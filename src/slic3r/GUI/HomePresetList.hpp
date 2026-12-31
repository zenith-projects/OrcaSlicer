#pragma once

#include "libslic3r/Preset.hpp"

#include <string>

#include <wx/panel.h>
#include <wx/string.h>
#include <wx/timer.h>

class Button;
class TextInput;
class wxBoxSizer;
class wxScrolledWindow;
class wxStaticText;

namespace Slic3r {
namespace GUI {

// The printers or filaments the user owns, shown on the home page beside the settings of the selected one.
// The tab that hosts those settings hides its own preset chooser meanwhile (Tab::set_hosted_in_home()).
class HomePresetList : public wxPanel
{
public:
    explicit HomePresetList(wxWindow* parent);

    // `type` is TYPE_PRINTER or TYPE_FILAMENT.
    void show_type(Preset::Type type);
    // Brings the selected preset into view; the list must be laid out at its final size.
    void scroll_to_selected();
    // Stops following the presets until the next show_type().
    void pause();

private:
    PresetCollection& collection() const;
    bool              listed(const Preset& preset, const std::string& selected) const;
    std::string       signature() const;
    void              rebuild(bool force);
    void              queue_pick(const std::string& name);
    void              save_or_delete(bool save);

    Preset::Type      m_type{Preset::TYPE_INVALID};
    wxStaticText*     m_title{nullptr};
    wxStaticText*     m_count{nullptr};
    ::TextInput*      m_search{nullptr};
    wxScrolledWindow* m_scroll{nullptr};
    wxBoxSizer*       m_rows{nullptr};
    wxWindow*         m_selected_row{nullptr}; // null: the selected preset is not listed
    ::Button*         m_delete{nullptr};
    // Presets change from many places (tabs, sidebar, cloud sync, automation), so the list compares what it
    // shows with the presets on a timer instead of hooking every one of them.
    wxTimer           m_timer;
    std::string       m_signature;
    bool              m_pick_queued{false};
};

} // namespace GUI
} // namespace Slic3r
