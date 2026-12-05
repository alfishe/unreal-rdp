// SPDX-License-Identifier: GPL-3.0-or-later
// A private headless GNOME Shell (Wayland, no physical outputs) on its own
// D-Bus session bus. Its only monitor is the virtual one that the ScreenCast
// stream creates, sized to the RDP client.
#pragma once

#include <memory>
#include <string>
#include <sys/types.h>

#include "session/bus_forward.h"

namespace urdp {

// Services of the server's own session bus that a headless session's bus
// gets from it (HeadlessShell::start).
struct SessionForwards
{
    bool secrets = true;    // the user's keyring, org.freedesktop.secrets
    bool documents = true;  // the document portal, org.freedesktop.portal.Documents
};

class HeadlessShell
{
public:
    HeadlessShell() = default;
    ~HeadlessShell();
    HeadlessShell(const HeadlessShell&) = delete;
    HeadlessShell& operator=(const HeadlessShell&) = delete;

    // Starts the shell as the desktop session `desktop` (a session file name
    // like "ubuntu"; empty: the user's own choice from the display manager)
    // and waits until mutter's ScreenCast service is up. `profile`: the
    // browser profiles' directory name (session_environment()).
    // `forwards`: services of the server's own session bus served on the
    // session's bus (bus_forward.h); off, the session's bus activates its own.
    bool start(const std::string& wayland_display, const std::string& desktop = {},
               const std::string& profile = "headless", SessionForwards forwards = {});
    void stop();
    const std::string& bus_address() const { return bus_address_; }

private:
    pid_t pid_ = -1;  // process group leader (dbus-run-session)
    std::string wayland_display_;
    std::string tag_;  // URDP_SESSION=..., session_procs.h
    int alive_fd_ = -1;  // write end of the pipe the shell watches for our exit
    std::string bus_address_;
    std::unique_ptr<BusForward> secrets_;
    std::unique_ptr<BusForward> documents_;
};

}  // namespace urdp
