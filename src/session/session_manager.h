// SPDX-License-Identifier: GPL-3.0-or-later
// The session manager of the headless desktop (org.gnome.SessionManager).
//
// In a normal GNOME login gnome-session provides it; the headless shell runs
// without gnome-session, so its Log Out did nothing. This is the part of the
// interface that gnome-shell uses:
//   - Logout(mode): mode 0 asks the user first through the shell's own end
//     session dialog (org.gnome.SessionManager.EndSessionDialog, the
//     dialog confirms by itself when its countdown runs out); 1 (no
//     confirmation) and 2 (forced) log out at once. Logging out calls the
//     on_logout handler, the owner then ends the desktop.
//   - CanShutdown is false and Shutdown/Reboot fail: the desktop is a
//     session on a shared machine, its user does not turn the machine off.
//   - IsInhibited is false, nothing registers inhibitors.
//   - SessionIsActive is true.
//   - Presence (/org/gnome/SessionManager/Presence): the user's status
//     (available, busy for Do Not Disturb), kept and announced.
//
// It also makes a new desktop open on the desktop, never on the overview. A
// shell opens the overview with its startup animation and keeps it open if
// it can grab the input at the animation's end. A headless shell draws
// nothing until the first client's virtual monitor is there, so the
// animation runs only then, when the server's virtual input devices are
// there too: the grab works and the overview stays (3 runs in 4 on a test
// host; Ubuntu's dock is meant to skip it, but does not). So for
// kStartupOverviewSeconds after the desktop's first virtual monitor
// (first_monitor()) the manager closes the overview whenever it is open. The
// cost: an overview the user opens on purpose in those seconds closes too.
// URDP_AB_STARTUP_OVERVIEW=1 leaves the shell's startup overview alone (A/B).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GMainContext GMainContext;
typedef struct _GMainLoop GMainLoop;
typedef struct _GSource GSource;

namespace urdp {

class SessionManager
{
public:
    // Seconds the end session dialog counts down before it confirms.
    static constexpr unsigned kConfirmSeconds = 60;
    // How long after the desktop's first virtual monitor an open overview is
    // closed; the shell's startup animation ends well within it.
    static constexpr unsigned kStartupOverviewSeconds = 10;

    SessionManager() = default;
    ~SessionManager();
    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    // Connects to the desktop's bus and takes the name. on_logout is called
    // from the manager's own thread; it must not call stop().
    bool start(const std::string& bus_address, std::function<void()> on_logout);
    void stop();

    // The desktop got its first virtual monitor: its shell's startup
    // animation runs now. Any thread; once per start().
    void first_monitor();

private:
    friend struct SessionManagerCalls;
    void logout(unsigned mode);
    void confirmed();

    std::function<void()> on_logout_;
    GMainContext* ctx_ = nullptr;
    GMainLoop* loop_ = nullptr;
    std::thread thread_;
    GDBusConnection* bus_ = nullptr;
    unsigned objects_[2] = {0, 0};
    unsigned dialog_signal_ = 0;
    unsigned presence_ = 0;
    std::atomic<bool> logged_out_{false};
    // the startup overview watch; armed_ and ctx_ under mx_, the rest on the
    // manager's thread
    std::mutex mx_;
    bool overview_armed_ = false;
    bool keep_startup_overview_ = false;  // URDP_AB_STARTUP_OVERVIEW
    GSource* overview_timer_ = nullptr;
    int64_t overview_until_ = 0;  // monotonic us
    bool overview_asking_ = false;
    bool overview_closed_ = false;
};

}  // namespace urdp
