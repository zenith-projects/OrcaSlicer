#include "WebViewDialog.hpp"

#include "CloudProvider.hpp"
#include "I18N.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "libslic3r_version.h"

#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <algorithm>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>

#include <utility>
#include <wx/event.h>
#include <wx/panel.h>
#include <wx/gdicmn.h>
#include "slic3r/GUI/GUI.hpp"
#include "libslic3r/Utils.hpp"
#include <wx/log.h>
#include "libslic3r/Config.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "Plater.hpp"
#include "ParamsDialog.hpp"
#include "ParamsPanel.hpp"
#include "Tab.hpp"
#include "PresetComboBoxes.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include <algorithm>
#include <cstdio>
#include <vector>
#include <wx/filefn.h>
#include <wx/filename.h>
#include <sstream>
#include <string>
#include <nlohmann/json.hpp>
#include <functional>
#include <cstddef>
#include <wx/dialog.h>
#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/timer.h>
#include <wx/textctrl.h>
#include <wx/toolbar.h>
#include <wx/textdlg.h>
#include <wx/toplevel.h>
#include <wx/url.h>
#include <wx/uri.h>
#include <wx/menu.h>
#include <wx/button.h>
#include <wx/scrolwin.h>

#include <slic3r/GUI/Widgets/WebView.hpp>
#include <slic3r/GUI/Widgets/WebViewHostDialog.hpp>
#include <wx/webview.h>
#include <wx/utils.h>
#include <wx/window.h>

#ifdef __linux__
#include <webkit2/webkit2.h>
#endif
#include <wx/infobar.h>

namespace pt = boost::property_tree;
using json = nlohmann::json;

namespace Slic3r {
namespace GUI {
    wxDECLARE_EVENT(EVT_RESPONSE_MESSAGE, wxCommandEvent);

    wxDEFINE_EVENT(EVT_RESPONSE_MESSAGE, wxCommandEvent);

    #define LOGIN_INFO_UPDATE_TIMER_ID 10002

// OrcaCloud is a native pane of its own: the site refuses to be framed
// (x-frame-options: DENY / CSP frame-ancestors 'none').
static const char *const kCloudUrl = "https://cloud.orcaslicer.com";
// #LeftBoard in resources/web/homepage/css/home.css is a 262px column plus a 1px right
// border; the homepage keeps that width as the nav column while the cloud pane is open.
static const int kLeftNavWidth = 220 + 1; // 1px border

// The home page's strings (resources/web/homepage), keyed by their data-i18n and T() ids.
static json home_page_strings()
{
    return {
        {"login", _u8L("Login")},
        // TRN Short badge on a recent project that was published (a published 3MF). Keep it about three letters long.
        {"published_badge", _u8L("PUB")},
        {"not_signed_in", _u8L("Not signed in")},
        {"plugin_not_detected", _u8L("Bambu Network plug-in not detected. Click <a>here</a> to install it.")},
        {"log_out", _u8L("Log Out")},
        {"recent", _u8L("Recent")},
        {"new_project", _u8L("New Project")},
        {"create_new_project", _u8L("Create new project")},
        {"open_project", _u8L("Open Project")},
        {"recently_opened", _u8L("Recently opened")},
        {"clear_all", _u8L("Clear all")},
        {"remove", _u8L("Remove")},
        {"show_in_folder", _u8L("Show in folder")},
    };
}

    BEGIN_EVENT_TABLE(WebViewPanel, wxPanel)
    EVT_TIMER(LOGIN_INFO_UPDATE_TIMER_ID, WebViewPanel::OnFreshLoginStatus)
    END_EVENT_TABLE()



WebViewPanel::WebViewPanel(wxWindow *parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
 {
    m_home_url = file_url_from_path(boost::filesystem::path(resources_dir()) / "web/homepage/index.html");
    wxString strlang = wxGetApp().current_language_code_safe();
    if (strlang != "")
        m_home_url += "?lang=" + strlang;

    wxBoxSizer* topsizer = new wxBoxSizer(wxVERTICAL);
    
#if !BBL_RELEASE_TO_PUBLIC
    // Create the button
    bSizer_toolbar = new wxBoxSizer(wxHORIZONTAL);

    m_button_back = new wxButton(this, wxID_ANY, _L_CONTEXT("Back", "Navigation"), wxDefaultPosition, wxDefaultSize, 0);
    m_button_back->Enable(false);
    bSizer_toolbar->Add(m_button_back, 0, wxALL, 5);

    m_button_forward = new wxButton(this, wxID_ANY, _L("Forward"), wxDefaultPosition, wxDefaultSize, 0);
    m_button_forward->Enable(false);
    bSizer_toolbar->Add(m_button_forward, 0, wxALL, 5);

    m_button_stop = new wxButton(this, wxID_ANY, _L("Stop"), wxDefaultPosition, wxDefaultSize, 0);

    bSizer_toolbar->Add(m_button_stop, 0, wxALL, 5);

    m_button_reload = new wxButton(this, wxID_ANY, _L("Reload"), wxDefaultPosition, wxDefaultSize, 0);
    bSizer_toolbar->Add(m_button_reload, 0, wxALL, 5);

    m_url = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    bSizer_toolbar->Add(m_url, 1, wxALL | wxEXPAND, 5);

    m_button_tools = new wxButton(this, wxID_ANY, _L("Tools"), wxDefaultPosition, wxDefaultSize, 0);
    bSizer_toolbar->Add(m_button_tools, 0, wxALL, 5);

    topsizer->Add(bSizer_toolbar, 0, wxEXPAND, 0);
    bSizer_toolbar->Show(false);

    // Create panel for find toolbar.
    wxPanel* panel = new wxPanel(this);
    topsizer->Add(panel, wxSizerFlags().Expand());

    // Create sizer for panel.
    wxBoxSizer* panel_sizer = new wxBoxSizer(wxVERTICAL);
    panel->SetSizer(panel_sizer);
#endif //BBL_RELEASE_TO_PUBLIC
    // Create the info panel
    m_info = new wxInfoBar(this);
    topsizer->Add(m_info, wxSizerFlags().Expand());
    // Create the webview
    create_browser();
    m_reset_on_show = WebView::NeedsRecreateOnShow();
    SetSizer(topsizer);

    // The homepage shell is the left nav column; when OrcaCloud opens, its page lives in a
    // second native pane beside it (the site refuses to be framed).
    m_content_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_content_sizer->Add(m_browser, wxSizerFlags().Expand().Proportion(1));
    topsizer->Add(m_content_sizer, wxSizerFlags().Expand().Proportion(1));

    // Log backend information
    /* m_browser->GetUserAgent() may lead crash
    if (wxGetApp().get_mode() == comDevelop) {
        wxLogMessage(wxWebView::GetBackendVersionInfo().ToString());
        wxLogMessage("Backend: %s Version: %s", m_browser->GetClassInfo()->GetClassName(),
            wxWebView::GetBackendVersionInfo().ToString());
        wxLogMessage("User Agent: %s", m_browser->GetUserAgent());
    }
    */

    // Create the Tools menu
    m_tools_menu = new wxMenu();
    wxMenuItem* viewSource = m_tools_menu->Append(wxID_ANY, _L("View Source"));
    wxMenuItem* viewText = m_tools_menu->Append(wxID_ANY, _L("View Text"));
    m_tools_menu->AppendSeparator();
    m_tools_handle_navigation = m_tools_menu->AppendCheckItem(wxID_ANY, _L("Handle Navigation"));
    m_tools_handle_new_window = m_tools_menu->AppendCheckItem(wxID_ANY, _L("Handle New Windows"));
    m_tools_menu->AppendSeparator();

    //Create an editing menu
    wxMenu* editmenu = new wxMenu();
    m_edit_cut = editmenu->Append(wxID_ANY, _L("Cut"));
    m_edit_copy = editmenu->Append(wxID_ANY, _L("Copy"));
    m_edit_paste = editmenu->Append(wxID_ANY, _L("Paste"));
    editmenu->AppendSeparator();
    m_edit_undo = editmenu->Append(wxID_ANY, _L("Undo"));
    m_edit_redo = editmenu->Append(wxID_ANY, _L("Redo"));
    editmenu->AppendSeparator();
    m_edit_mode = editmenu->AppendCheckItem(wxID_ANY, _L("Edit Mode"));
    m_tools_menu->AppendSubMenu(editmenu, "Edit");

    wxMenu* script_menu = new wxMenu;
    m_script_string = script_menu->Append(wxID_ANY, "Return String");
    m_script_integer = script_menu->Append(wxID_ANY, "Return integer");
    m_script_double = script_menu->Append(wxID_ANY, "Return double");
    m_script_bool = script_menu->Append(wxID_ANY, "Return bool");
    m_script_object = script_menu->Append(wxID_ANY, "Return JSON object");
    m_script_array = script_menu->Append(wxID_ANY, "Return array");
    m_script_dom = script_menu->Append(wxID_ANY, "Modify DOM");
    m_script_undefined = script_menu->Append(wxID_ANY, "Return undefined");
    m_script_null = script_menu->Append(wxID_ANY, "Return null");
    m_script_date = script_menu->Append(wxID_ANY, "Return Date");
    m_script_message = script_menu->Append(wxID_ANY, "Send script message");
    m_script_custom = script_menu->Append(wxID_ANY, "Custom script");
    m_tools_menu->AppendSubMenu(script_menu, _L("Run Script"));
    wxMenuItem* addUserScript = m_tools_menu->Append(wxID_ANY, _L("Add user script"));
    wxMenuItem* setCustomUserAgent = m_tools_menu->Append(wxID_ANY, _L("Set custom user agent"));

    //Selection menu
    wxMenu* selection = new wxMenu();
    m_selection_clear = selection->Append(wxID_ANY, _L("Clear Selection"));
    m_selection_delete = selection->Append(wxID_ANY, _L("Delete Selection"));
    wxMenuItem* selectall = selection->Append(wxID_ANY, _L("Select All"));

    editmenu->AppendSubMenu(selection, "Selection");

    wxMenuItem* loadscheme = m_tools_menu->Append(wxID_ANY, _L("Custom Scheme Example"));
    wxMenuItem* usememoryfs = m_tools_menu->Append(wxID_ANY, _L("Memory File System Example"));

    m_context_menu = m_tools_menu->AppendCheckItem(wxID_ANY, _L("Enable Context Menu"));
    m_dev_tools = m_tools_menu->AppendCheckItem(wxID_ANY, _L("Enable Dev Tools"));

    //By default we want to handle navigation and new windows
    m_tools_handle_navigation->Check();
    m_tools_handle_new_window->Check();

    //Zoom
    m_zoomFactor = 100;

    // Connect the button events
#if !BBL_RELEASE_TO_PUBLIC
    Bind(wxEVT_BUTTON, &WebViewPanel::OnBack, this, m_button_back->GetId());
    Bind(wxEVT_BUTTON, &WebViewPanel::OnForward, this, m_button_forward->GetId());
    Bind(wxEVT_BUTTON, &WebViewPanel::OnStop, this, m_button_stop->GetId());
    Bind(wxEVT_BUTTON, &WebViewPanel::OnReload, this, m_button_reload->GetId());
    Bind(wxEVT_BUTTON, &WebViewPanel::OnToolsClicked, this, m_button_tools->GetId());
    Bind(wxEVT_TEXT_ENTER, &WebViewPanel::OnUrl, this, m_url->GetId());

#endif //BBL_RELEASE_TO_PUBLIC

    // Connect the webview events
    Bind(wxEVT_WEBVIEW_NAVIGATING, &WebViewPanel::OnNavigationRequest, this);
    Bind(wxEVT_WEBVIEW_NAVIGATED, &WebViewPanel::OnNavigationComplete, this);
    Bind(wxEVT_WEBVIEW_LOADED, &WebViewPanel::OnDocumentLoaded, this);
    Bind(wxEVT_WEBVIEW_TITLE_CHANGED, &WebViewPanel::OnTitleChanged, this);
    Bind(wxEVT_WEBVIEW_ERROR, &WebViewPanel::OnError, this);
    Bind(wxEVT_WEBVIEW_NEWWINDOW, &WebViewPanel::OnNewWindow, this);
    Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &WebViewPanel::OnScriptMessage, this);
    Bind(EVT_RESPONSE_MESSAGE, &WebViewPanel::OnScriptResponseMessage, this);

    // Connect the menu events
    Bind(wxEVT_MENU, &WebViewPanel::OnViewSourceRequest, this, viewSource->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnViewTextRequest, this, viewText->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnCut, this, m_edit_cut->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnCopy, this, m_edit_copy->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnPaste, this, m_edit_paste->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnUndo, this, m_edit_undo->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRedo, this, m_edit_redo->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnMode, this, m_edit_mode->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptString, this, m_script_string->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptInteger, this, m_script_integer->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptDouble, this, m_script_double->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptBool, this, m_script_bool->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptObject, this, m_script_object->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptArray, this, m_script_array->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptDOM, this, m_script_dom->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptUndefined, this, m_script_undefined->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptNull, this, m_script_null->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptDate, this, m_script_date->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptMessage, this, m_script_message->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnRunScriptCustom, this, m_script_custom->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnAddUserScript, this, addUserScript->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnSetCustomUserAgent, this, setCustomUserAgent->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnClearSelection, this, m_selection_clear->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnDeleteSelection, this, m_selection_delete->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnSelectAll, this, selectall->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnLoadScheme, this, loadscheme->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnUseMemoryFS, this, usememoryfs->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnEnableContextMenu, this, m_context_menu->GetId());
    Bind(wxEVT_MENU, &WebViewPanel::OnEnableDevTools, this, m_dev_tools->GetId());

    //Connect the idle events
    Bind(wxEVT_IDLE, &WebViewPanel::OnIdle, this);
    Bind(wxEVT_CLOSE_WINDOW, &WebViewPanel::OnClose, this);

    m_LoginUpdateTimer = nullptr;
    update_mode();
 }

WebViewPanel::~WebViewPanel()
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << " Start";
    SetEvtHandlerEnabled(false);
    
    delete m_tools_menu;

    if (m_LoginUpdateTimer != nullptr) {
        m_LoginUpdateTimer->Stop();
        delete m_LoginUpdateTimer;
        m_LoginUpdateTimer = NULL;
    }
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << " End";
}


void WebViewPanel::create_browser()
{
    // Created empty and loaded after the strings are added, so the first load already has them.
    m_browser = WebView::CreateWebView(this, wxEmptyString);
    m_browser->AddUserScript(wxString::FromUTF8(WebViewHostDialog::localized_strings_script(home_page_strings())));
    WebView::LoadUrl(m_browser, m_home_url);
    m_browser->Hide();
}

// The cloud page gets its own native view, created on first use and kept alive afterwards
// so its session and scroll position survive hiding.
void WebViewPanel::create_cloud_browser()
{
    m_cloud_browser = WebView::CreateWebView(this, wxEmptyString);

#ifdef __linux__
    // The pane's web session is a cookie (guide §3), and WebKitGTK keeps cookies only in memory
    // unless a persistent store is set up, so without this the sign-in is lost on every restart
    // (and on every reset_browser). Each wxWebView has its own context, so give the cloud pane its
    // own store instead of sharing PrinterWebView's. Mirrors PrinterWebView::create_browser.
    if (auto* wv = static_cast<WebKitWebView*>(m_cloud_browser->GetNativeBackend())) {
        const auto cookies_path = boost::filesystem::path(data_dir() + "/cache/cloud_cookies.db");
        auto*      cookie_manager = webkit_web_context_get_cookie_manager(webkit_web_view_get_context(wv));
        webkit_cookie_manager_set_persistent_storage(cookie_manager, cookies_path.c_str(),
                                                     WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    }
#endif

    // Webview events are command events, so they would otherwise propagate up to the
    // panel's handlers, which drive the homepage view. Keep the cloud pane's events here.
    m_cloud_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_NAVIGATED, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_LOADED, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_TITLE_CHANGED, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_ERROR, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, &WebViewPanel::OnCloudWebViewEvent, this);
    m_cloud_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &WebViewPanel::OnCloudWebViewEvent, this);

    m_cloud_browser->Hide();
    if (m_content_sizer)
        m_content_sizer->Add(m_cloud_browser, wxSizerFlags().Expand().Proportion(1));
}

// The scheme://host[:port] origin of an http(s) URL, lower-cased and with the default port
// dropped, or empty for any other scheme or a malformed URL. Comparing origins (not a string
// prefix) is what keeps a lookalike host such as "https://cloud.orcaslicer.com.evil.com" out.
static wxString http_origin_of(const wxString& url)
{
    const wxURI uri(url);
    if (!uri.HasScheme() || !uri.HasServer())
        return {};
    const wxString scheme = uri.GetScheme().Lower();
    if (scheme != "http" && scheme != "https")
        return {};
    wxString origin = scheme + "://" + uri.GetServer().Lower();
    const wxString port = uri.GetPort();
    if (!port.IsEmpty() && port != (scheme == "https" ? "443" : "80"))
        origin += ":" + port;
    return origin;
}

// Whether a NAVIGATING event will replace the pane's top-level document rather than load a
// subframe. Edge and macOS report the target frame; WebKitGTK does not (IsTargetMainFrame() is
// always false there), so a user-gesture navigation stands in: a page's own embedded frames load
// without a gesture and stay put, while a user following a link to another site does not.
static bool cloud_navigation_is_top_level(const wxWebViewEvent& evt)
{
#ifdef __WXGTK__
    return evt.GetNavigationAction() == wxWEBVIEW_NAV_ACTION_USER;
#else
    return evt.IsTargetMainFrame();
#endif
}

// Sends an off-site navigation to the system browser instead of embedding it. Deferred: this runs
// inside a native webview navigation callback, so launching must not re-enter it.
static void open_cloud_url_externally(const wxString& url)
{
    if (url.empty())
        return;
    BOOST_LOG_TRIVIAL(info) << "cloud pane: opening externally " << WebView::RedactUrl(url).ToUTF8().data();
    wxGetApp().CallAfter([url] { wxLaunchDefaultBrowser(url); });
}

// Consumed on the cloud view so it never reaches the homepage handlers. {web} pages stay in the
// pane; every other site (OAuth providers included) opens in the system browser (guide §3).
void WebViewPanel::OnCloudWebViewEvent(wxWebViewEvent& evt)
{
    const wxEventType event_type = evt.GetEventType();
    if (event_type == wxEVT_WEBVIEW_NAVIGATING) {
        const wxString url = evt.GetURL();
        // Guide §3: keep every {web} page in the pane and open other sites (OAuth providers
        // included) in the system browser. Only top-level navigations are diverted, and
        // should_divert_cloud_url() excludes same-origin URLs and internal schemes.
        if (should_divert_cloud_url(url) && cloud_navigation_is_top_level(evt)) {
            evt.Veto();
            open_cloud_url_externally(url);
        }
    } else if (event_type == wxEVT_WEBVIEW_NEWWINDOW) {
        const wxString url = evt.GetURL();
        if (!url.empty()) {
            if (is_cloud_origin(url))
                load_cloud_url(url);
            else
                open_cloud_url_externally(url);
        }
        evt.Veto();
    } else if (event_type == wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED) {
        on_cloud_script_message(evt.GetString().utf8_string());
    } else if (event_type == wxEVT_WEBVIEW_LOADED || event_type == wxEVT_WEBVIEW_ERROR) {
        // A Start URL deferred behind a sign-out (see load_cloud_after_signout).
        if (!m_cloud_after_signout_url.IsEmpty()) {
            const wxString next = std::exchange(m_cloud_after_signout_url, wxString());
            load_cloud_url(next);
        }
    }
}

// The page asks for a web session by posting JSON through window.wx; only the newest request
// counts (tracked in GUI_App). Nothing here touches the UI directly: the desktop login dialog and
// the network mint must not run on the webview's message-dispatch stack.
void WebViewPanel::on_cloud_script_message(const std::string& body)
{
    const json msg = json::parse(body, nullptr, false);
    if (msg.is_discarded() || !msg.is_object() || msg.value("command", std::string()) != "request_web_session")
        return;

    std::string state;
    if (msg.contains("data") && msg["data"].is_object())
        state = msg["data"].value("state", std::string());
    if (state.empty())
        return;

    wxGetApp().CallAfter([state = std::move(state)] { wxGetApp().request_cloud_web_session(state); });
}

void WebViewPanel::apply_cloud_layout(bool cloud_on)
{
    if (!m_content_sizer)
        return;

    // A side pane (cloud or preset settings) pins the homepage to the nav column.
    const bool side_on = cloud_on || m_preset_panel_hosted;
    if (m_browser) {
        if (wxSizerItem* item = m_content_sizer->GetItem(m_browser))
            item->SetProportion(side_on ? 0 : 1);
        // kLeftNavWidth is in DIP: the web view's CSS px are DIP, so scale to physical pixels.
        m_browser->SetMinSize(side_on ? m_browser->FromDIP(wxSize(kLeftNavWidth, -1)) : wxDefaultSize);
    }
    Layout();
}

static void set_preset_choices_visible(bool show)
{
    for (Preset::Type type : { Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER }) {
        Tab* tab = wxGetApp().get_tab(type);
        if (!tab)
            continue;
        tab->set_hosted_in_home(!show);
    }
}

static std::string config_text(const DynamicPrintConfig& cfg, const char* key)
{
    if (const auto* values = cfg.option<ConfigOptionStrings>(key))
        return values->values.empty() ? std::string() : values->values.front();
    if (const auto* value = cfg.option<ConfigOptionString>(key))
        return value->value;
    return {};
}

static std::string config_number(const DynamicPrintConfig& cfg, const char* key)
{
    const auto* values = cfg.option<ConfigOptionFloats>(key);
    if (!values || values->values.empty())
        return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", values->values.front());
    return buf;
}

static wxColour mix_colour(const wxColour& a, const wxColour& b, double t)
{
    const auto ch = [t](unsigned char x, unsigned char y) {
        return static_cast<unsigned char>(x * (1.0 - t) + y * t);
    };
    return wxColour(ch(a.Red(), b.Red()), ch(a.Green(), b.Green()), ch(a.Blue(), b.Blue()));
}

static wxColour parse_filament_colour(const std::string& raw)
{
    if (raw.empty())
        return wxColour();
    std::string text = raw;
    if (text.front() != '#')
        text.insert(text.begin(), '#');
    const wxColour colour(wxString::FromUTF8(text));
    return colour.IsOk() ? colour : wxColour();
}

class PresetCard : public wxPanel
{
public:
    PresetCard(wxWindow* parent, const wxColour& base, const wxColour& hover, const wxColour& selected, bool on)
        : wxPanel(parent), m_base(base), m_hover_bg(hover), m_selected(on)
    {
        SetBackgroundColour(on ? selected : base);
        const auto enter = [this](wxMouseEvent& event) {
            set_hover(true);
            event.Skip();
        };
        const auto leave = [this](wxMouseEvent& event) {
            const wxPoint point = ScreenToClient(wxGetMousePosition());
            if (!GetClientRect().Contains(point))
                set_hover(false);
            event.Skip();
        };
        Bind(wxEVT_ENTER_WINDOW, enter);
        Bind(wxEVT_LEAVE_WINDOW, leave);
        m_enter = enter;
        m_leave = leave;
    }

    void watch(wxWindow* child)
    {
        child->Bind(wxEVT_ENTER_WINDOW, m_enter);
        child->Bind(wxEVT_LEAVE_WINDOW, m_leave);
    }

private:
    void set_hover(bool on)
    {
        if (m_selected || m_hover == on)
            return;
        m_hover = on;
        SetBackgroundColour(on ? m_hover_bg : m_base);
        Refresh();
    }

    wxColour m_base;
    wxColour m_hover_bg;
    bool m_selected{false};
    bool m_hover{false};
    std::function<void(wxMouseEvent&)> m_enter;
    std::function<void(wxMouseEvent&)> m_leave;
};

class HomePresetList : public wxPanel
{
public:
    HomePresetList(wxWindow* parent)
        : wxPanel(parent)
    {
        SetBackgroundColour(wxGetApp().get_window_default_clr());
        auto* sizer = new wxBoxSizer(wxVERTICAL);

        auto* head = new wxBoxSizer(wxHORIZONTAL);
        m_title = new wxStaticText(this, wxID_ANY, wxEmptyString);
        m_title->SetFont(wxGetApp().bold_font());
        m_title->SetForegroundColour(wxGetApp().get_label_clr_default());
        m_count = new wxStaticText(this, wxID_ANY, wxEmptyString);
        m_count->SetFont(wxGetApp().normal_font());
        m_count->SetForegroundColour(wxGetApp().get_label_clr_default());
        head->Add(m_title, 1, wxALIGN_CENTER_VERTICAL);
        head->Add(m_count, 0, wxALIGN_CENTER_VERTICAL);
        sizer->Add(head, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

        m_search = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxBORDER_SIMPLE);
        m_search->SetHint(wxString::FromUTF8("Buscar"));
        m_search->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { rebuild(true); });
        sizer->Add(m_search, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

        m_scroll = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
        m_scroll->SetScrollRate(0, FromDIP(16));
        m_scroll->SetBackgroundColour(GetBackgroundColour());
        m_rows = new wxBoxSizer(wxVERTICAL);
        m_scroll->SetSizer(m_rows);
        sizer->Add(m_scroll, 1, wxEXPAND | wxTOP, FromDIP(6));

        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        m_save = new Button(this, wxString::FromUTF8("Salvar"));
        m_save->SetStyle(ButtonStyle::Confirm, ButtonType::Expanded);
        m_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { run_preset_action(true); });
        m_remove = new Button(this, wxString::FromUTF8("Remover"));
        m_remove->SetStyle(ButtonStyle::Alert, ButtonType::Expanded);
        m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { run_preset_action(false); });
        actions->Add(m_save, 1, wxEXPAND | wxRIGHT, FromDIP(8));
        actions->Add(m_remove, 1, wxEXPAND);
        sizer->Add(actions, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM | wxTOP, FromDIP(12));

        SetSizer(sizer);
        SetMinSize(FromDIP(wxSize(320, -1)));
        m_timer.SetOwner(this);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { rebuild(false); });
    }

    void show_type(Preset::Type type)
    {
        const bool switched = m_title->GetLabel().empty() || m_type != type;
        m_type = type;
        const bool filament = type != Preset::TYPE_PRINTER;
        m_title->SetLabel(filament ? wxString::FromUTF8("Filamentos") : wxString::FromUTF8("Impressoras"));
        m_search->SetHint(filament ? wxString::FromUTF8("Buscar filamento") : wxString::FromUTF8("Buscar impressora"));
        if (switched)
            m_search->ChangeValue(wxEmptyString);
        rebuild(true);
        if (!m_timer.IsRunning())
            m_timer.Start(600);
    }

    void pause()
    {
        m_timer.Stop();
    }

    void run_preset_action(bool save)
    {
        m_timer.Stop();
        if (Tab* tab = wxGetApp().get_tab(m_type)) {
            if (save)
                tab->save_preset();
            else
                tab->delete_preset();
        }
        if (IsShown())
            m_timer.Start(600);
        rebuild(true);
    }

    // The click is still inside the card. Rebuilding now would delete that window
    // before wx finishes the mouse event.
    void queue_pick(const std::string& name)
    {
        if (m_pick_queued || m_in_rebuild)
            return;
        m_pick_queued = true;
        const Preset::Type type = m_type;
        CallAfter([this, name, type] {
            m_pick_queued = false;
            if (!IsShown() || m_type != type)
                return;
            Tab* tab = wxGetApp().get_tab(m_type);
            if (!tab)
                return;
            const std::string current = Preset::remove_suffix_modified(collection().get_edited_preset().name);
            m_timer.Stop();
            if (current != name)
                tab->select_preset(name);
            if (IsShown())
                m_timer.Start(600);
            rebuild(true);
        });
    }

private:
    PresetCollection& collection() const
    {
        PresetBundle* bundle = wxGetApp().preset_bundle;
        return m_type == Preset::TYPE_PRINTER ? bundle->printers : bundle->filaments;
    }

    std::string signature() const
    {
        if (!wxGetApp().preset_bundle)
            return {};
        PresetCollection& presets = collection();
        const std::string selected = Preset::remove_suffix_modified(presets.get_edited_preset().name);
        std::string sig = selected;
        sig.push_back(presets.current_is_dirty() ? '1' : '0');
        for (const Preset& preset : presets.get_presets()) {
            if (!listed(preset, selected))
                continue;
            sig.push_back('\n');
            sig += preset.name;
            sig += config_text(preset.config, "filament_type");
            sig += config_text(preset.config, "filament_vendor");
            sig += config_text(preset.config, "default_filament_colour");
            sig += config_number(preset.config, "filament_cost");
            sig += config_number(preset.config, "nozzle_diameter");
        }
        return sig;
    }

    bool listed(const Preset& preset, const std::string& selected) const
    {
        if (preset.is_default || !preset.is_visible)
            return false;
        if (preset.is_user() || preset.name == selected)
            return true;
        return m_type == Preset::TYPE_PRINTER && preset.is_compatible;
    }

    void rebuild(bool force)
    {
        if (m_in_rebuild || !wxGetApp().preset_bundle)
            return;
        const std::string sig = signature();
        if (Tab* tab = wxGetApp().get_tab(m_type))
            if (TabPresetComboBox* choice = tab->get_combo_box())
                if (choice->IsShown())
                    choice->Hide();
        if (!force && sig == m_signature)
            return;

        m_in_rebuild = true;
        m_signature = sig;

        PresetCollection& presets = collection();
        const std::string selected = Preset::remove_suffix_modified(presets.get_edited_preset().name);
        const bool dirty = presets.current_is_dirty();
        const wxColour bg = wxGetApp().get_window_default_clr();
        const wxColour selected_bg = wxGetApp().get_color_selected_btn_bg();
        const wxColour text = wxGetApp().get_label_clr_default();
        const wxColour muted(
            (text.Red() * 2 + bg.Red()) / 3,
            (text.Green() * 2 + bg.Green()) / 3,
            (text.Blue() * 2 + bg.Blue()) / 3);

        struct Card
        {
            std::string name;
            std::string group;
            bool user{false};
            wxString title;
            wxString detail;
            wxColour swatch;
            bool has_swatch{false};
        };
        const wxString query = m_search->GetValue().Lower();
        const bool filament = m_type != Preset::TYPE_PRINTER;
        const wxString dot = wxString::FromUTF8(" \xc2\xb7 ");
        std::vector<Card> cards;
        for (const Preset& preset : presets.get_presets()) {
            if (!listed(preset, selected))
                continue;
            Card card;
            card.name = preset.name;
            card.user = preset.is_user();
            card.title = wxString::FromUTF8(preset.name);
            wxString detail;
            const auto add_detail = [&](const wxString& part) {
                if (part.empty())
                    return;
                if (!detail.empty())
                    detail += dot;
                detail += part;
            };
            if (filament) {
                const std::string type_name = config_text(preset.config, "filament_type");
                card.group = type_name.empty() ? "Outros" : type_name;
                add_detail(wxString::FromUTF8(config_text(preset.config, "filament_vendor")));
                const std::string price = config_number(preset.config, "filament_cost");
                if (!price.empty() && price != "0")
                    add_detail(wxString::FromUTF8(price + " / kg"));
                card.swatch = parse_filament_colour(config_text(preset.config, "default_filament_colour"));
                card.has_swatch = card.swatch.IsOk();
            } else {
                card.group = preset.vendor && !preset.vendor->name.empty() ? preset.vendor->name : "Outras";
                const std::string nozzle = config_number(preset.config, "nozzle_diameter");
                if (!nozzle.empty())
                    add_detail(wxString::FromUTF8(nozzle + " mm"));
            }
            if (preset.name == selected && dirty)
                add_detail(wxString::FromUTF8("alterado"));
            card.detail = detail;
            if (!query.empty()) {
                const wxString hay = (card.title + " " + card.detail + " " + wxString::FromUTF8(card.group)).Lower();
                if (hay.Find(query) == wxNOT_FOUND)
                    continue;
            }
            cards.push_back(std::move(card));
        }
        std::sort(cards.begin(), cards.end(), [](const Card& a, const Card& b) {
            const bool a_other = a.group == "Outros" || a.group == "Outras";
            const bool b_other = b.group == "Outros" || b.group == "Outras";
            if (a_other != b_other)
                return !a_other;
            if (a.group != b.group)
                return a.group < b.group;
            if (a.user != b.user)
                return a.user > b.user;
            return a.title.CmpNoCase(b.title) < 0;
        });

        int scroll_x = 0;
        int scroll_y = 0;
        m_scroll->GetViewStart(&scroll_x, &scroll_y);
        m_rows->Clear(true);
        m_count->SetLabel(wxString::Format("%u", static_cast<unsigned>(cards.size())));
        m_count->SetForegroundColour(muted);

        const wxColour card_bg = mix_colour(bg, text, wxGetApp().dark_mode() ? 0.08 : 0.04);
        m_search->SetBackgroundColour(card_bg);
        m_search->SetForegroundColour(text);
        const wxColour card_hover = mix_colour(bg, selected_bg, 0.18);
        const wxColour card_on = mix_colour(bg, selected_bg, 0.32);
        const wxColour accent(0, 150, 136);
        std::string previous_group;
        for (const Card& card : cards) {
            if (card.group != previous_group) {
                previous_group = card.group;
                auto* header = new wxStaticText(m_scroll, wxID_ANY, wxString::FromUTF8(card.group));
                header->SetFont(wxGetApp().bold_font());
                header->SetForegroundColour(muted);
                m_rows->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(14));
            }

            const bool is_selected = card.name == selected;
            auto* row = new PresetCard(m_scroll, card_bg, card_hover, card_on, is_selected);
            auto* row_sizer = new wxBoxSizer(wxHORIZONTAL);
            auto* bar = new wxPanel(row, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(3, -1)));
            bar->SetBackgroundColour(is_selected ? accent : card_bg);
            bar->SetMinSize(FromDIP(wxSize(3, -1)));
            row_sizer->Add(bar, 0, wxEXPAND);

            auto* body = new wxBoxSizer(wxVERTICAL);
            auto* name = new wxStaticText(row, wxID_ANY, card.title, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
            name->SetFont(wxGetApp().bold_font());
            name->SetForegroundColour(text);
            if (card.has_swatch) {
                auto* line = new wxBoxSizer(wxHORIZONTAL);
                auto* swatch = new wxPanel(row, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(14, 14)));
                swatch->SetMinSize(FromDIP(wxSize(14, 14)));
                swatch->SetMaxSize(FromDIP(wxSize(14, 14)));
                swatch->SetBackgroundColour(card.swatch);
                line->Add(swatch, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
                line->Add(name, 1, wxALIGN_CENTER_VERTICAL);
                body->Add(line, 0, wxEXPAND);
                row->watch(swatch);
            } else {
                body->Add(name, 0, wxEXPAND);
            }
            row->watch(name);
            if (!card.detail.empty()) {
                auto* line = new wxStaticText(row, wxID_ANY, card.detail, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
                line->SetFont(wxGetApp().normal_font());
                line->SetForegroundColour(muted);
                body->Add(line, 0, wxEXPAND | wxTOP, FromDIP(2));
                row->watch(line);
            }
            row_sizer->Add(body, 1, wxEXPAND | wxALL, FromDIP(10));
            row->SetSizer(row_sizer);
            m_rows->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(8));

            const std::string preset_name = card.name;
            const auto pick = [this, preset_name](wxMouseEvent&) { queue_pick(preset_name); };
            row->Bind(wxEVT_LEFT_UP, pick);
            bar->Bind(wxEVT_LEFT_UP, pick);
            for (wxWindow* child : row->GetChildren())
                child->Bind(wxEVT_LEFT_UP, pick);
        }

        if (cards.empty()) {
            auto* empty = new wxStaticText(m_scroll, wxID_ANY,
                query.empty()
                    ? (filament ? wxString::FromUTF8("Nenhum filamento criado") : wxString::FromUTF8("Nenhuma impressora"))
                    : wxString::FromUTF8("Nenhum resultado"));
            empty->SetForegroundColour(muted);
            empty->Wrap(FromDIP(260));
            m_rows->Add(empty, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
        }

        if (m_remove)
            m_remove->Enable(presets.get_edited_preset().can_overwrite());

        m_scroll->FitInside();
        m_scroll->Scroll(scroll_x, scroll_y);
        m_scroll->Layout();
        Layout();
        m_in_rebuild = false;
    }

    Preset::Type m_type{Preset::TYPE_FILAMENT};
    wxStaticText* m_title{nullptr};
    wxStaticText* m_count{nullptr};
    wxTextCtrl* m_search{nullptr};
    wxScrolledWindow* m_scroll{nullptr};
    wxBoxSizer* m_rows{nullptr};
    Button* m_save{nullptr};
    Button* m_remove{nullptr};
    wxTimer m_timer;
    std::string m_signature;
    bool m_in_rebuild{false};
    bool m_pick_queued{false};
};

void WebViewPanel::show_preset_panel(const wxString& kind)
{
    const Preset::Type type = kind == wxS("printer") ? Preset::TYPE_PRINTER : Preset::TYPE_FILAMENT;
    MainFrame* frame = wxGetApp().mainframe;
    if (!frame || !frame->m_param_dialog || !m_content_sizer)
        return;
    ParamsDialog* dialog = frame->m_param_dialog;
    ParamsPanel* panel = dialog->panel();
    Tab* tab = wxGetApp().get_tab(type);
    if (!panel || !tab)
        return;

    if (cloud_mode_active())
        set_cloud_mode(false);

    if (panel->GetParent() != this) {
        if (wxWindow* parent = panel->GetParent())
            if (wxSizer* sizer = parent->GetSizer())
                sizer->Detach(panel);
        panel->Reparent(this);
    }

    if (!m_preset_list) {
        m_preset_list = new HomePresetList(this);
        m_preset_list->Hide();
    }
    if (m_content_sizer->GetItem(panel))
        m_content_sizer->Detach(panel);
    if (!m_content_sizer->GetItem(m_preset_list))
        m_content_sizer->Add(m_preset_list, 0, wxEXPAND);
    if (!m_content_sizer->GetItem(panel))
        m_content_sizer->Add(panel, 1, wxEXPAND);

    m_preset_panel_hosted = true;
    m_preset_kind = kind;
    m_preset_list->pause();
    m_preset_list->Show();
    panel->Show();
    // Filament and printer share this page. Clear it before the other tab builds,
    // or the printer costs stay on screen after switching back to filament.
    panel->clear_page();
    panel->set_active_tab(tab);
    apply_cloud_layout(cloud_mode_active());
    tab->OnActivate();
    tab->restore_last_select_item();
    set_preset_choices_visible(false);
    m_preset_list->show_type(type);
    wxGetApp().UpdateDarkUIWin(panel);
    RunScript(wxString::Format("SetManageMode('%s')", kind));
}

void WebViewPanel::release_preset_panel()
{
    if (!m_preset_panel_hosted)
        return;

    MainFrame* frame = wxGetApp().mainframe;
    ParamsDialog* dialog = frame ? frame->m_param_dialog : nullptr;
    ParamsPanel* panel = dialog ? dialog->panel() : nullptr;
    if (panel && panel->GetParent() == this) {
        if (m_content_sizer)
            m_content_sizer->Detach(panel);
        panel->Reparent(dialog);
        if (wxSizer* sizer = dialog->GetSizer()) {
            sizer->Add(panel, 1, wxEXPAND);
            dialog->Layout();
        }
    }

    if (m_preset_list) {
        m_preset_list->pause();
        m_preset_list->Hide();
    }
    set_preset_choices_visible(true);

    m_preset_panel_hosted = false;
    m_preset_kind.clear();
    apply_cloud_layout(cloud_mode_active());
    RunScript("SetManageMode('')");
}

void WebViewPanel::load_cloud_url(const wxString& url)
{
    if (url.empty())
        return;
    // Track the origin of whatever the pane is told to load (Start URL, Complete URL, sign-out or
    // the plain cloud fallback), so navigation policy has the right origin from the first load on.
    const wxString origin = http_origin_of(url);
    if (!origin.IsEmpty())
        m_cloud_base_url = origin;
    if (!m_cloud_browser)
        return;
    // Raw LoadURL: WebView::LoadUrl re-serialises through wxURI, which must not alter the
    // fragment that carries the one-time handoff token. Log only the redacted URL.
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << WebView::RedactUrl(url).ToUTF8().data();
    m_cloud_browser->LoadURL(url);
}

bool WebViewPanel::is_cloud_origin(const wxString& url) const
{
    const wxString origin = http_origin_of(url);
    return !origin.IsEmpty() && !m_cloud_base_url.IsEmpty() && origin == m_cloud_base_url;
}

bool WebViewPanel::should_divert_cloud_url(const wxString& url) const
{
    const wxString origin = http_origin_of(url);
    // Unknown cloud origin or a non-web scheme: never divert (the pane must keep working).
    if (origin.IsEmpty() || m_cloud_base_url.IsEmpty())
        return false;
    return origin != m_cloud_base_url;
}

// Explicit sign-out ends the pane's own web session. That session is a cookie JS cannot clear
// (HttpOnly, guide §3/§8) and ClearHistory() is a no-op on WebKitGTK, so drop the pane's stored
// data natively. wx 3.3.2 ignores the type mask on every backend (any non-zero mask clears
// everything) and needs an invalid `since` to delete cookies, so the default "all" call is used.
void WebViewPanel::clear_cloud_storage()
{
    if (m_cloud_browser)
        m_cloud_browser->ClearBrowsingData(wxWEBVIEW_BROWSING_DATA_ALL);
}

void WebViewPanel::load_cloud_after_signout(const wxString& url)
{
    if (m_cloud_pending_signout && !m_cloud_signout_url.IsEmpty()) {
        // The pane did not exist when the user signed out, so its persisted session must be
        // cleared before the sign-out page runs and `url` loads once that navigation finishes
        // (see OnCloudWebViewEvent).
        m_cloud_pending_signout    = false;
        m_cloud_after_signout_url  = url;
        clear_cloud_storage();
        load_cloud_url(m_cloud_signout_url);
        return;
    }
    load_cloud_url(url);
}

void WebViewPanel::schedule_cloud_load(const wxString& url)
{
    if (!m_cloud_browser) {
        load_cloud_after_signout(url);
        return;
    }
    // CreateWebView queues the "wx" handler add on the view (macOS/Linux); queue the load behind
    // it so the page's first scripts already see the bridge (guide §3).
    m_cloud_browser->CallAfter([this, url]() { load_cloud_after_signout(url); });
}

void WebViewPanel::cloud_signed_out(const wxString& signout_url)
{
    if (signout_url.empty())
        return;
    m_cloud_signout_url = signout_url;
    // The next Start URL must re-seed the pane (it now reflects the signed-out state), so forget
    // the previous seed regardless of which branch below runs.
    m_cloud_seed_url.clear();
    if (m_cloud_browser) {
        m_cloud_pending_signout = false;
        // Run the sign-out page (ends the server-side session), then clear the pane's stored data.
        load_cloud_url(signout_url);
        clear_cloud_storage();
    } else {
        // Pane never opened this run: clear the persisted session on its first open.
        m_cloud_pending_signout = true;
    }
}

void WebViewPanel::set_cloud_mode(bool on, const wxString& url, const wxString& page_url)
{
    if (on)
        release_preset_panel();
    if (on) {
        // load_cloud_url records the origin from whatever it loads, including the plain cloud
        // fallback used when `url` is empty.
        if (!m_cloud_browser) {
            create_cloud_browser();
            m_cloud_seed_url = url;
            schedule_cloud_load(url.empty() ? wxString(kCloudUrl) : url);
        } else if (!page_url.empty()) {
            // The pane already holds a session, so an explicit page loads straight in; the handoff is
            // only needed to establish one, not to reach an ordinary page.
            load_cloud_url(page_url);
        } else if (!url.empty() && url != m_cloud_seed_url) {
            // Re-seed only when the Start URL actually changed — a login, an account switch or a
            // sign-out changes it; an ordinary re-open does not (guide §8). Reloading an unchanged
            // Start URL re-runs the page's auth check on every open, which flashes "Signing you
            // in…" and re-requests a session (guide §10: mint when the page asks, not per open).
            // The pane is kept alive, so an unchanged open just shows the page it already holds.
            m_cloud_seed_url = url;
            load_cloud_after_signout(url);
        }
        m_cloud_browser->Show();
        // The homepage shell owns the nav highlight and the cloud-mode layout class. A native open
        // (not the page's own GotoCloud) must ask it to switch; the page's SetCloudMode no-ops if it
        // already did. OnDocumentLoaded re-applies this when the homepage was still loading.
        RunScript("SetCloudMode(true)");
    } else if (m_cloud_browser) {
        // Closing keeps the pane alive with its session, so re-opening does not have to sign in
        // again (guide §10). Nothing is cleared here.
        m_cloud_browser->Hide();
    }
    apply_cloud_layout(on && m_cloud_browser != nullptr);
}

void WebViewPanel::reset_browser()
{
    // Rebuild both views the same way, keeping the cloud pane's open/closed state.
    const bool cloud_on = m_cloud_browser && m_cloud_browser->IsShown();

    m_browser->Destroy(); // also removes it from the sizer
    create_browser();
    m_content_sizer->Insert(size_t(0), m_browser, wxSizerFlags().Expand().Proportion(1));

    if (m_cloud_browser) {
        m_cloud_browser->Destroy();
        m_cloud_browser = nullptr;
        create_cloud_browser();
        schedule_cloud_load(wxString(kCloudUrl));
        m_cloud_browser->Show(cloud_on);
        // The rebuilt pane holds no seed, so the next open loads the Start URL again.
        m_cloud_seed_url.clear();
    }

    apply_cloud_layout(cloud_on);
}

bool WebViewPanel::Show(bool show)
{
    if (show && std::exchange(m_reset_on_show, false))
        reset_browser();
    return wxPanel::Show(show);
}

void WebViewPanel::load_url(wxString& url)
{
    this->Show();
    this->Raise();
    m_url->ChangeValue(url);

    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage(m_url->GetValue());
    m_browser->LoadURL(url);
    m_browser->SetFocus();
    UpdateState();
}

/**
    * Method that retrieves the current state from the web control and updates the GUI
    * the reflect this current state.
    */
void WebViewPanel::UpdateState()
{
#if !BBL_RELEASE_TO_PUBLIC
    if (m_browser->CanGoBack()) {
        m_button_back->Enable(true);
    }
    else {
        m_button_back->Enable(false);
    }
    if (m_browser->CanGoForward()) {
        m_button_forward->Enable(true);
    }
    else {
        m_button_forward->Enable(false);
    }
    if (m_browser->IsBusy())
    {
        m_button_stop->Enable(true);
    }
    else
    {
        m_button_stop->Enable(false);
    }

    //SetTitle(m_browser->GetCurrentTitle());
    m_url->SetValue(m_browser->GetCurrentURL());
#endif //BBL_RELEASE_TO_PUBLIC
}

void WebViewPanel::OnIdle(wxIdleEvent& WXUNUSED(evt))
{
#if !BBL_RELEASE_TO_PUBLIC
    if (m_browser->IsBusy())
    {
        wxSetCursor(wxCURSOR_ARROWWAIT);
        m_button_stop->Enable(true);
    }
    else
    {
        wxSetCursor(wxNullCursor);
        m_button_stop->Enable(false);
    }
#endif //BBL_RELEASE_TO_PUBLIC
}

/**
    * Callback invoked when user entered an URL and pressed enter
    */
void WebViewPanel::OnUrl(wxCommandEvent& WXUNUSED(evt))
{
    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage(m_url->GetValue());
    m_browser->LoadURL(m_url->GetValue());
    m_browser->SetFocus();
    UpdateState();
}

/**
    * Callback invoked when user pressed the "back" button
    */
void WebViewPanel::OnBack(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->GoBack();
    UpdateState();
}

/**
    * Callback invoked when user pressed the "forward" button
    */
void WebViewPanel::OnForward(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->GoForward();
    UpdateState();
}

/**
    * Callback invoked when user pressed the "stop" button
    */
void WebViewPanel::OnStop(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Stop();
    UpdateState();
}

/**
    * Callback invoked when user pressed the "reload" button
    */
void WebViewPanel::OnReload(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Reload();
    UpdateState();
}

void WebViewPanel::OnCut(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Cut();
}

void WebViewPanel::OnCopy(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Copy();
}

void WebViewPanel::OnPaste(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Paste();
}

void WebViewPanel::OnUndo(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Undo();
}

void WebViewPanel::OnRedo(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->Redo();
}

void WebViewPanel::OnMode(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->SetEditable(m_edit_mode->IsChecked());
}

void WebViewPanel::OnLoadScheme(wxCommandEvent& WXUNUSED(evt))
{
    wxPathList pathlist;
    pathlist.Add(".");
    pathlist.Add("..");
    pathlist.Add("../help");
    pathlist.Add("../../../samples/help");

    wxFileName helpfile(pathlist.FindValidPath("doc.zip"));
    helpfile.MakeAbsolute();
    wxString path = helpfile.GetFullPath();
    //Under MSW we need to flip the slashes
    path.Replace("\\", "/");
    path = "wxfs:///" + path + ";protocol=zip/doc.htm";
    m_browser->LoadURL(path);
}

void WebViewPanel::OnUseMemoryFS(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->LoadURL("memory:page1.htm");
}

void WebViewPanel::OnEnableContextMenu(wxCommandEvent& evt)
{
    m_browser->EnableContextMenu(evt.IsChecked());
}

void WebViewPanel::OnEnableDevTools(wxCommandEvent& evt)
{
    m_browser->EnableAccessToDevTools(evt.IsChecked());
}

void WebViewPanel::OnClose(wxCloseEvent& evt)
{
    this->Hide();
}

void WebViewPanel::OnFreshLoginStatus(wxTimerEvent &event)
{
    if (WebViewPanel::if_built() == this) {
        auto* app_config = Slic3r::GUI::wxGetApp().app_config;
        if (app_config && app_config->get_stealth_mode()) return;
        Slic3r::GUI::wxGetApp().get_login_info(ORCA_CLOUD_PROVIDER);
        if (app_config && app_config->has_cloud_provider(BBL_CLOUD_PROVIDER)) {
            Slic3r::GUI::wxGetApp().get_login_info(BBL_CLOUD_PROVIDER);
        }
    }
}

void WebViewPanel::SetLoginPanelVisibility(bool bshow)
{
    wxString strJS = wxString::Format("SetLoginPanelVisibility(%s)", bshow ? "true" : "false");
    RunScript(strJS);
}
void WebViewPanel::SendRecentList(int images)
{
    boost::property_tree::wptree req;
    boost::property_tree::wptree data;
    wxGetApp().mainframe->get_recent_projects(data, images);
    req.put(L"sequence_id", "");
    req.put(L"command", L"get_recent_projects");
    req.put_child(L"response", data);
    std::wostringstream oss;
    pt::write_json(oss, req, false);
    RunScript(wxString::Format("window.postMessage(%s)", oss.str()));
}

void WebViewPanel::SendDesignStaffpick(bool on)
{
    // if (on) {
    //     get_design_staffpick(0, 60, [this](std::string body) {
    //         if (body.empty() || body.front() != '{') {
    //             BOOST_LOG_TRIVIAL(warning) << "get_design_staffpick failed " + body;
    //             return;
    //         }
    //         CallAfter([this, body] {
    //             auto body2 = from_u8(body);
    //             body2.insert(1, "\"command\": \"modelmall_model_advise_get\", ");
    //             RunScript(wxString::Format("window.postMessage(%s)", body2));
    //         });
    //     });
    // } else {
    //     std::string body2 = "{\"total\":0, \"hits\":[]}";
    //     body2.insert(1, "\"command\": \"modelmall_model_advise_get\", ");
    //     RunScript(wxString::Format("window.postMessage(%s)", body2));
    // }
}

void WebViewPanel::OpenModelDetail(std::string id, NetworkAgent *agent)
{
    std::string url;
    if ((agent ? agent->get_model_mall_detail_url(&url, id, wxGetApp().get_printer_cloud_provider()) : get_model_mall_detail_url(&url, id)) == 0)
    {
        if (url.find("?") != std::string::npos) 
        { 
            url += "&from=orcaslicer";
        } else {
            url += "?from=orcaslicer";
        }
        
        wxLaunchDefaultBrowser(url); 
    }
}

void WebViewPanel::SendLoginInfo()
{
    if (wxGetApp().getAgent()) {
        std::string login_info = wxGetApp().getAgent()->build_login_info();
        wxString strJS = wxString::Format("window.postMessage(%s)", login_info);
        RunScript(strJS);
    }
}

void WebViewPanel::ShowNetpluginTip()
{
    // Install Network Plugin
    const auto bblnetwork_enabled =wxGetApp().app_config->get_bool("installed_networking");
    if(!bblnetwork_enabled) {
        return;
    }
    bool        bValid       = wxGetApp().is_compatibility_version();

    int nShow = 0;
    if (!bValid) nShow = 1;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": bValid=%1%, nShow=%2%")%bValid %nShow;

    json m_Res           = json::object();
    m_Res["command"]     = "network_plugin_installtip";
    m_Res["sequence_id"] = "10001";
    m_Res["show"]        = nShow;

    wxString strJS = wxString::Format("window.postMessage(%s)", m_Res.dump(-1, ' ', false, json::error_handler_t::ignore));

    RunScript(strJS);
}

void WebViewPanel::SendCloudProvidersInfo()
{
    auto* app_config = wxGetApp().app_config;
    if (!app_config)
        return;

    json j;
    j["command"] = "cloud_providers_info";
    json data;
    json provider_array = json::array();

    if (!app_config->get_hide_login_side_panel()) {
        auto providers = app_config->get_cloud_providers();
        for (const auto& p : providers) {
            provider_array.push_back(p);
        }
    }

    data["providers"] = provider_array;
    j["data"] = data;

    wxString strJS = wxString::Format("window.postMessage(%s)", j.dump());
    RunScript(strJS);
}

void WebViewPanel::get_design_staffpick(int offset, int limit, std::function<void(std::string)> callback)
{
    // auto host = wxGetApp().get_http_url(wxGetApp().app_config->get_country_code(), "v1/design-service/design/staffpick");
    // std::string url = (boost::format("%1%/?offset=%2%&limit=%3%") % host % offset % limit).str();

    // Http http = Http::get(url);
    // http.header("accept", "application/json")
    //     .header("Content-Type", "application/json")
    //     .on_complete([this, callback](std::string body, unsigned status) { callback(body); })
    //     .on_error([this, callback](std::string body, std::string error, unsigned status) {
    //         callback(body);
    //     })
    //     .perform();
}

int WebViewPanel::get_model_mall_detail_url(std::string *url, std::string id)
{
    // https://makerhub-qa.bambu-lab.com/en/models/2077
    std::string h = wxGetApp().get_model_http_url(wxGetApp().app_config->get_country_code());
    auto l = wxGetApp().current_language_code_safe();
    if (auto n = l.find('_'); n != std::string::npos)
        l = l.substr(0, n);
    *url = (boost::format("%1%%2%/models/%3%") % h % l % id).str();
    return 0;
}

void WebViewPanel::update_mode()
{
    GetSizer()->Show(size_t(0), wxGetApp().app_config->get("internal_developer_mode") == "true");
    GetSizer()->Layout();
}

/**
    * Callback invoked when there is a request to load a new page (for instance
    * when the user clicks a link)
    */
void WebViewPanel::OnNavigationRequest(wxWebViewEvent& evt)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << WebView::RedactUrl(evt.GetURL()).ToUTF8().data();
    const wxString &url = evt.GetURL();
    if (url.StartsWith("File://") || url.StartsWith("file://")) {
        if (!url.Contains("/web/homepage/index.html")) {
            auto file = wxURL::Unescape(wxURL(url).GetPath());
#ifdef _WIN32
            if (file.StartsWith('/'))
                file = file.Mid(1);
            else
                file = "//" + file; // When file from network location
#endif
            wxGetApp().plater()->load_files(wxArrayString{1, &file});
            evt.Veto();
            return;
        }
    }

    if (m_info->IsShown())
    {
        m_info->Dismiss();
    }

    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage("%s", "Navigation request to '" + evt.GetURL() + "' (target='" +
            evt.GetTarget() + "')");

    //If we don't want to handle navigation then veto the event and navigation
    //will not take place, we also need to stop the loading animation
    if (!m_tools_handle_navigation->IsChecked())
    {
        evt.Veto();
        m_button_stop->Enable(false);
    }
    else
    {
        UpdateState();
    }
}

/**
    * Callback invoked when a navigation request was accepted
    */
void WebViewPanel::OnNavigationComplete(wxWebViewEvent& evt)
{
    m_browser->Show();
    Layout();
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << WebView::RedactUrl(evt.GetURL()).ToUTF8().data();
    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage("%s", "Navigation complete; url='" + evt.GetURL() + "'");
    UpdateState();
    ShowNetpluginTip();
}

/**
    * Callback invoked when a page is finished loading
    */
void WebViewPanel::OnDocumentLoaded(wxWebViewEvent& evt)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << evt.GetTarget().ToUTF8().data();
    // Only notify if the document is the main frame, not a subframe
    if (evt.GetURL() == m_browser->GetCurrentURL())
    {
        if (wxGetApp().get_mode() == comDevelop)
            wxLogMessage("%s", "Document loaded; url='" + evt.GetURL() + "'");
    }
    // A reloaded homepage loses its cloud-mode class; restore it if the pane is open.
    if (m_cloud_browser && m_cloud_browser->IsShown())
        RunScript("SetCloudMode(true)");
    else if (m_preset_panel_hosted)
        RunScript(wxString::Format("SetManageMode('%s')", m_preset_kind));
    UpdateState();
    SendCloudProvidersInfo();
}

void WebViewPanel::OnTitleChanged(wxWebViewEvent &evt)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << evt.GetString().ToUTF8().data();
    // wxGetApp().CallAfter([this] { SendRecentList(); });
}

/**
    * On new window, we veto to stop extra windows appearing
    */
void WebViewPanel::OnNewWindow(wxWebViewEvent& evt)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << WebView::RedactUrl(evt.GetURL()).ToUTF8().data();
    wxString flag = " (other)";

    if (evt.GetNavigationAction() == wxWEBVIEW_NAV_ACTION_USER)
    {
        flag = " (user)";
    }

    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage("%s", "New window; url='" + evt.GetURL() + "'" + flag);

    //If we handle new window events then just load them in this window as we
    //are a single window browser
    if (m_tools_handle_new_window->IsChecked())
        m_browser->LoadURL(evt.GetURL());

    UpdateState();
}

void WebViewPanel::OnScriptMessage(wxWebViewEvent& evt)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << evt.GetString().ToUTF8().data();
    // update login status
    if (m_LoginUpdateTimer == nullptr) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Create Timer";
        m_LoginUpdateTimer = new wxTimer(this, LOGIN_INFO_UPDATE_TIMER_ID);
        m_LoginUpdateTimer->Start(2000);
    }

    if (wxGetApp().get_mode() == comDevelop)
        wxLogMessage("Script message received; value = %s, handler = %s", evt.GetString(), evt.GetMessageHandler());
    std::string response = wxGetApp().handle_web_request(evt.GetString().ToUTF8().data());
    if (response.empty()) return;

    /* remove \n in response string */
    response.erase(std::remove(response.begin(), response.end(), '\n'), response.end());
    if (!response.empty()) {
        m_response_js = wxString::Format("window.postMessage('%s')", response);
        wxCommandEvent* event = new wxCommandEvent(EVT_RESPONSE_MESSAGE, this->GetId());
        wxQueueEvent(this, event);
    }
    else {
        m_response_js.clear();
    }
}

void WebViewPanel::OnScriptResponseMessage(wxCommandEvent& WXUNUSED(evt))
{
    if (!m_response_js.empty()) {
        RunScript(m_response_js);
    }
}

/**
    * Invoked when user selects the "View Source" menu item
    */
void WebViewPanel::OnViewSourceRequest(wxCommandEvent& WXUNUSED(evt))
{
    SourceViewDialog dlg(this, m_browser->GetPageSource());
    dlg.ShowModal();
}

/**
    * Invoked when user selects the "View Text" menu item
    */
void WebViewPanel::OnViewTextRequest(wxCommandEvent& WXUNUSED(evt))
{
    wxDialog textViewDialog(this, wxID_ANY, "Page Text",
        wxDefaultPosition, wxSize(700, 500),
        wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);

    wxTextCtrl* text = new wxTextCtrl(this, wxID_ANY, m_browser->GetPageText(),
        wxDefaultPosition, wxDefaultSize,
        wxTE_MULTILINE |
        wxTE_RICH |
        wxTE_READONLY);

    wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(text, 1, wxEXPAND);
    SetSizer(sizer);
    textViewDialog.ShowModal();
}

/**
    * Invoked when user selects the "Menu" item
    */
void WebViewPanel::OnToolsClicked(wxCommandEvent& WXUNUSED(evt))
{
    if (m_browser->GetCurrentURL() == "")
        return;

    m_edit_cut->Enable(m_browser->CanCut());
    m_edit_copy->Enable(m_browser->CanCopy());
    m_edit_paste->Enable(m_browser->CanPaste());

    m_edit_undo->Enable(m_browser->CanUndo());
    m_edit_redo->Enable(m_browser->CanRedo());

    m_selection_clear->Enable(m_browser->HasSelection());
    m_selection_delete->Enable(m_browser->HasSelection());

    m_context_menu->Check(m_browser->IsContextMenuEnabled());
    m_dev_tools->Check(m_browser->IsAccessToDevToolsEnabled());

    wxPoint position = ScreenToClient(wxGetMousePosition());
    PopupMenu(m_tools_menu, position.x, position.y);
}

void WebViewPanel::RunScript(const wxString& javascript)
{
    // Remember the script we run in any case, so the next time the user opens
    // the "Run Script" dialog box, it is shown there for convenient updating.
    m_javascript = javascript;

    if (!m_browser) return;

    WebView::RunScript(m_browser, javascript);
}

void WebViewPanel::OnRunScriptString(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("setCount(345);");
}

void WebViewPanel::OnRunScriptInteger(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(a){return a;}f(123);");
}

void WebViewPanel::OnRunScriptDouble(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(a){return a;}f(2.34);");
}

void WebViewPanel::OnRunScriptBool(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(a){return a;}f(false);");
}

void WebViewPanel::OnRunScriptObject(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(){var person = new Object();person.name = 'Foo'; \
    person.lastName = 'Bar';return person;}f();");
}

void WebViewPanel::OnRunScriptArray(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(){ return [\"foo\", \"bar\"]; }f();");
}

void WebViewPanel::OnRunScriptDOM(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("document.write(\"Hello World!\");");
}

void WebViewPanel::OnRunScriptUndefined(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(){var person = new Object();}f();");
}

void WebViewPanel::OnRunScriptNull(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(){return null;}f();");
}

void WebViewPanel::OnRunScriptDate(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("function f(){var d = new Date('10/08/2017 21:30:40'); \
    var tzoffset = d.getTimezoneOffset() * 60000; \
    return new Date(d.getTime() - tzoffset);}f();");
}

void WebViewPanel::OnRunScriptMessage(wxCommandEvent& WXUNUSED(evt))
{
    RunScript("window.wx.postMessage('This is a web message');");
}

void WebViewPanel::OnRunScriptCustom(wxCommandEvent& WXUNUSED(evt))
{
    wxTextEntryDialog dialog
    (
        this,
        "Please enter JavaScript code to execute",
        wxGetTextFromUserPromptStr,
        m_javascript,
        wxOK | wxCANCEL | wxCENTRE | wxTE_MULTILINE
    );
    if (dialog.ShowModal() != wxID_OK)
        return;

    RunScript(dialog.GetValue());
}

void WebViewPanel::OnAddUserScript(wxCommandEvent& WXUNUSED(evt))
{
    wxString userScript = "window.wx_test_var = 'wxWidgets webview sample';";
    wxTextEntryDialog dialog
    (
        this,
        "Enter the JavaScript code to run as the initialization script that runs before any script in the HTML document.",
        wxGetTextFromUserPromptStr,
        userScript,
        wxOK | wxCANCEL | wxCENTRE | wxTE_MULTILINE
    );
    if (dialog.ShowModal() != wxID_OK)
        return;

    if (!m_browser->AddUserScript(dialog.GetValue()))
        wxLogError("Could not add user script");
}

void WebViewPanel::OnSetCustomUserAgent(wxCommandEvent& WXUNUSED(evt))
{
    wxString customUserAgent = "Mozilla/5.0 (iPhone; CPU iPhone OS 13_1_3 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/13.0.1 Mobile/15E148 Safari/604.1";
    wxTextEntryDialog dialog
    (
        this,
        "Enter the custom user agent string you would like to use.",
        wxGetTextFromUserPromptStr,
        customUserAgent,
        wxOK | wxCANCEL | wxCENTRE
    );
    if (dialog.ShowModal() != wxID_OK)
        return;

    if (!m_browser->SetUserAgent(customUserAgent))
        wxLogError("Could not set custom user agent");
}

void WebViewPanel::OnClearSelection(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->ClearSelection();
}

void WebViewPanel::OnDeleteSelection(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->DeleteSelection();
}

void WebViewPanel::OnSelectAll(wxCommandEvent& WXUNUSED(evt))
{
    m_browser->SelectAll();
}

/**
    * Callback invoked when a loading error occurs
    */
void WebViewPanel::OnError(wxWebViewEvent& evt)
{
#define WX_ERROR_CASE(type) \
    case type: \
    category = #type; \
    break;

    wxString category;
    switch (evt.GetInt())
    {
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_CONNECTION);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_CERTIFICATE);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_AUTH);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_SECURITY);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_NOT_FOUND);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_REQUEST);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_USER_CANCELLED);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_OTHER);
    }

    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": [" << category << "] " << evt.GetString().ToUTF8().data();

    if (wxGetApp().get_mode() == comDevelop) 
    {
        wxLogMessage("%s", "Error; url='" + evt.GetURL() + "', error='" + category + " (" + evt.GetString() + ")'");

        // Show the info bar with an error
        m_info->ShowMessage(wxString::Format(_L("An error occurred loading %s"), evt.GetURL()) + "\n" + "'" + category + "'", wxICON_ERROR);
    }

    UpdateState();
}


SourceViewDialog::SourceViewDialog(wxWindow* parent, wxString source) :
                  wxDialog(parent, wxID_ANY, "Source Code",
                           wxDefaultPosition, wxSize(700,500),
                           wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    wxTextCtrl* text = new wxTextCtrl(this, wxID_ANY, source,
                                      wxDefaultPosition, wxDefaultSize,
                                      wxTE_MULTILINE |
                                      wxTE_RICH |
                                      wxTE_READONLY);

    wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(text, 1, wxEXPAND);
    SetSizer(sizer);
}


} // GUI
} // Slic3r
