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
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GMainContext GMainContext;
typedef struct _GMainLoop GMainLoop;

namespace urdp {

class SessionManager
{
public:
    // Seconds the end session dialog counts down before it confirms.
    static constexpr unsigned kConfirmSeconds = 60;

    SessionManager() = default;
    ~SessionManager();
    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    // Connects to the desktop's bus and takes the name. on_logout is called
    // from the manager's own thread; it must not call stop().
    bool start(const std::string& bus_address, std::function<void()> on_logout);
    void stop();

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
};

}  // namespace urdp
