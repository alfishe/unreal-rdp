// SPDX-License-Identifier: GPL-3.0-or-later
// A mutter RemoteDesktop session with a linked ScreenCast stream.
//
// RemoteDesktop gives input injection, ScreenCast the PipeWire node with
// the picture. The stream is either a virtual monitor sized by the consumer
// (headless sessions) or an existing monitor (mirroring the console).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clip/clip_bridge.h"

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GMainContext GMainContext;
typedef struct _GMainLoop GMainLoop;
typedef struct _GVariant GVariant;

namespace urdp {

class MutterSession : public ClipDesktop
{
public:
    enum class StreamKind { VirtualMonitor, Monitor };
    enum class Cursor : uint32_t { Hidden = 0, Embedded = 1, Metadata = 2 };

    struct Config
    {
        std::string bus_address;  // empty: DBUS_SESSION_BUS_ADDRESS
        StreamKind kind = StreamKind::VirtualMonitor;
        std::string connector;    // for StreamKind::Monitor
        Cursor cursor = Cursor::Embedded;
        // The clipboard's signals (on the session's own thread, or in
        // start()); null: no clipboard. enable_clipboard() turns it on.
        std::function<void(const std::vector<std::string>& mimes, bool ours)> on_selection_owner;
        std::function<void(const std::string& mime, uint32_t serial)> on_selection_transfer;
    };

    MutterSession() = default;
    ~MutterSession();
    MutterSession(const MutterSession&) = delete;
    MutterSession& operator=(const MutterSession&) = delete;

    // Connector of the primary monitor of the compositor on that bus, empty
    // if there is none (for example a headless shell without a stream yet).
    static std::string primary_connector(const std::string& bus_address);

    // Creates the sessions and starts them; returns once the PipeWire node
    // of the stream is known.
    bool start(const Config& cfg, std::function<void()> on_closed);
    void stop();

    // A session outliving its connection (the server keeps a headless
    // session's virtual monitor for the next one): release() turns the
    // clipboard off and drops the connection's callbacks; rebind() gives
    // the next connection's. The clipboard's signals are subscribed in
    // start() only if Config had both callbacks: rebind() replaces them.
    void release();
    void rebind(std::function<void(const std::vector<std::string>& mimes, bool ours)> on_selection_owner,
                std::function<void(const std::string& mime, uint32_t serial)> on_selection_transfer,
                std::function<void()> on_closed);
    // The compositor closed the session (not our stop()): it cannot be used again.
    bool closed() const { return closed_; }
    uint32_t pipewire_node() const { return node_id_; }

    // Input; callable from any thread, nothing waits for replies.
    void key(int evdev_code, bool down);
    void button(int evdev_button, bool down);
    void motion_absolute(double x, double y);
    void axis_discrete(int axis, int steps);  // axis 0 vertical, 1 horizontal

    // The clipboard (EnableClipboard); false if the compositor refuses.
    // The ClipDesktop calls below block (D-Bus calls, the pipes); call
    // them from one thread, not the session's own.
    bool enable_clipboard();
    void offer(const std::vector<std::string>& mimes) override;
    std::optional<Bytes> read(const std::string& mime, size_t max_bytes) override;
    int accept(uint32_t serial) override;
    void complete(uint32_t serial, int handle, const std::optional<Bytes>& data) override;

private:
    void notify(const char* method, GVariant* args);

    GMainContext* ctx_ = nullptr;
    GMainLoop* loop_ = nullptr;
    std::thread loop_thread_;
    GDBusConnection* bus_ = nullptr;
    std::string rd_path_;
    std::string sc_path_;
    std::string stream_path_;
    std::atomic<uint32_t> node_id_{0};
    std::function<void()> on_closed_;  // and cfg_'s callbacks: under handlers_mx_
    mutable std::mutex handlers_mx_;
    // the desktop's clipboard owner as last announced (also while no
    // connection is bound: the next one starts from it); under handlers_mx_
    std::vector<std::string> owner_mimes_;
    bool owner_ours_ = false;
    bool owner_known_ = false;
    // EnableClipboard done in the compositor: mutter 46 refuses a second one
    std::atomic<bool> rd_clipboard_on_{false};
    void refuse(uint32_t serial);
    void unset_selection();
    std::atomic<bool> closed_{false};
    bool started_ = false;
    std::atomic<bool> stopping_{false};  // our own Stop: the Closed signal is expected
    Config cfg_;
    std::atomic<bool> clipboard_{false};
};

}  // namespace urdp
