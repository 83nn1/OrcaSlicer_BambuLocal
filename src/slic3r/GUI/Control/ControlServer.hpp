#pragma once

// Local control server: lets Claude (through the Claude Desktop extension) drive OrcaSlicer.
// See docs/HLSD/control-interface.md.
//
// Off unless "Allow control by Claude" is checked in Preferences. When on, OrcaSlicer listens on
// 127.0.0.1 only and accepts a request only with the token it writes to
// <data_dir>/claude_control.json, which the extension reads.

#include <string>

namespace Slic3r { namespace Control {

// App config keys.
constexpr const char* CONFIG_ENABLED = "claude_control_enabled";
constexpr const char* CONFIG_PORT    = "claude_control_port";
constexpr unsigned short DEFAULT_PORT = 13619;

// Starts or stops the server to match the preferences. GUI thread only.
void apply_server_settings();
// Stops the server; called when OrcaSlicer exits. GUI thread only.
void shutdown_server();
bool server_running();

// Packs the Claude Desktop extension shipped in resources/claude_desktop into a .mcpb file in the
// temp folder and opens it, which makes Claude Desktop offer to install it. Returns false and sets
// error when that fails.
bool install_claude_desktop_extension(std::string& error);

}} // namespace Slic3r::Control
