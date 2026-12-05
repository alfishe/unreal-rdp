// SPDX-License-Identifier: GPL-3.0-or-later
// Which desktop a headless session should be: the one the user logs in to.
//
// A bare gnome-shell runs plain GNOME. Distributions build their desktop on
// top of it with a shell mode and desktop names (Ubuntu: mode "ubuntu",
// XDG_CURRENT_DESKTOP=ubuntu:GNOME, which turn on the Ubuntu Dock and the
// rest of its extensions and settings). Both come from the session file the
// display manager starts, /usr/share/wayland-sessions/NAME.desktop.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace urdp {

struct DesktopSession
{
    std::string name;             // file name without .desktop: DESKTOP_SESSION
    std::string current_desktop;  // XDG_CURRENT_DESKTOP, colon separated
    std::string shell_mode;       // gnome-shell --mode, empty for the default
};

// Parses the [Desktop Entry] of a session file. Nullopt if it has no
// desktop entry or is hidden.
std::optional<DesktopSession> parse_session_file(std::string_view name, std::string_view text);

// The session to use: `wanted` (the user's choice from the display manager,
// or the --desktop option) if it is available, otherwise the first one by
// name. Empty if none is available.
std::string pick_session(const std::string& wanted, std::vector<std::string> available);

struct SessionEnvironment
{
    std::vector<std::string> shell;  // NAME=VALUE for gnome-shell, and so the applications it starts
    // for the session bus to start services with (UpdateActivationEnvironment)
    std::vector<std::pair<std::string, std::string>> activation;
    // NAME=VALUE of the inherited locale variables left out: locales this
    // system does not have (ssh passes the client's, LC_CTYPE=UTF-8 from a
    // Mac; gnome-terminal-server exits on them, glib warns)
    std::vector<std::string> dropped_locales;
};

// The environment of a headless desktop, from the server's own (`inherited`,
// NAME=VALUE).
//
// Browsers built on Chromium keep one process per profile, bound to the
// display it started on; starting one with a profile that is open in
// another session of the user only opens a window there. Until sessions of
// one user share a compositor, each headless desktop gets its own browser
// profiles: CHROME_CONFIG_HOME (default $XDG_STATE_HOME/unreal-rdp/`profile`,
// unless the server's environment sets it) stands in for ~/.config. The
// server names `profile` after its port, so servers running side by side
// do not share one, and a server keeps its own across restarts.
SessionEnvironment session_environment(const std::vector<std::string>& inherited,
                                       const std::optional<DesktopSession>& session,
                                       const std::string& wayland_display,
                                       const std::string& profile = "headless");

}  // namespace urdp
