#ifndef slic3r_GUI_ZenithConfigMCP_hpp_
#define slic3r_GUI_ZenithConfigMCP_hpp_

class wxFrame;

namespace Slic3r { namespace GUI {

// Localhost JSON-line channel for print and filament configuration.
// Listens on 127.0.0.1:13620. Every change runs on the wx main thread.
// Requests need the per-session token described in ZenithMcpChannel.hpp.
void start_zenith_config_mcp(wxFrame* main_frame);

// Drops the assistant's edit history. Called when another project is opened.
void clear_zenith_config_journal();

}}

#endif
