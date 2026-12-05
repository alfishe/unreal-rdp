// SPDX-License-Identifier: GPL-3.0-or-later
// Serves a well-known D-Bus name of one bus on another: every method call to
// the name on the target bus goes to the name's owner on the source bus, its
// reply or error comes back, and the owner's signals are sent on the target
// bus.
//
// Used for the secret service (org.freedesktop.secrets) of a headless
// session: its private bus would activate gnome-keyring, which finds the
// user's running daemon (of the user's own bus), hands the work to it and
// leaves, so the name never appears on the session's bus and every caller
// (the portal at its start, and with it the first GTK or SDL application)
// waits for the bus timeout, 25 s. Forwarded, the session uses the user's
// keyring, unlocked as it is.
//
// And for the document portal (org.freedesktop.portal.Documents): activated
// on the session's bus it cannot mount its FUSE file system on
// XDG_RUNTIME_DIR/doc, where the user's own portal has it, and exits at the
// first call; sandboxed applications (snaps) find their files there, so the
// session has to use the user's portal.
//
// Calls reach the source's owner from this process: a service that tells its
// callers apart by their process (the document portal does, sandboxed or
// not) sees every caller of the target bus as this one, unsandboxed.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GDBusMessage GDBusMessage;
typedef struct _GMainContext GMainContext;
typedef struct _GMainLoop GMainLoop;

namespace urdp {

class BusForward
{
public:
    BusForward() = default;
    ~BusForward();
    BusForward(const BusForward&) = delete;
    BusForward& operator=(const BusForward&) = delete;

    // Owns `name` on the bus at `to` for the owner of `name` on the bus at
    // `from`. A name without an owner on `from` is started there (D-Bus
    // activation, if the bus knows the service). Fails (and does nothing) if
    // `name` still has no owner on `from`: then the target bus keeps its own
    // way to provide it. Unix file descriptors go along both ways. Calls time out after
    // `timeout_ms` (the source's owner may wait for a person, an unlock).
    bool start(const std::string& from, const std::string& to, const std::string& name,
               int timeout_ms = 120000);
    void stop();
    bool running() const { return loop_ != nullptr; }
    // method calls forwarded so far (for tests and the log)
    unsigned calls() const { return calls_.load(); }
    // calls waiting for their reply from the source (a one-way call waits
    // for none)
    unsigned pending() const { return pending_.load(); }

    struct Call;

private:
    void run();
    void forward(GDBusMessage* msg);

    std::string name_;
    int timeout_ms_ = 120000;
    GDBusConnection* from_ = nullptr;
    GDBusConnection* to_ = nullptr;
    GMainContext* ctx_ = nullptr;
    GMainLoop* loop_ = nullptr;
    std::thread thread_;
    unsigned filter_ = 0;
    unsigned signals_ = 0;
    std::atomic<unsigned> calls_{0};
    std::atomic<unsigned> pending_{0};
};

}  // namespace urdp
