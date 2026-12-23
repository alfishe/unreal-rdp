// SPDX-License-Identifier: GPL-3.0-or-later
// RDP listener. Each connection runs in its own thread (see peer.cpp); one
// connection is active at a time and a new one replaces the old one, like a
// Windows console session.
#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "audio/audio_codec.h"
#include "capture/audio_sink.h"
#include "capture/mutter_session.h"
#include "encode/encoder.h"

namespace urdp {

struct ServerConfig
{
    std::string bind_address;  // empty: all addresses
    int port = 3389;
    std::string cert_file;
    std::string key_file;
    bool allow_no_auth = false;  // development only, see main.cpp
    // Login: the client's user name and password are checked by PAM with
    // this service (a file in /etc/pam.d; missing, PAM uses "other")
    std::string pam_service = "unreal-rdp";
    std::string pam_confdir;  // tests: service files from here

    // Session source
    std::string bus_address;  // compositor's D-Bus session bus
    MutterSession::StreamKind stream_kind = MutterSession::StreamKind::VirtualMonitor;
    // headless: the client may change the desktop size (display control)
    bool display_control = true;
    std::string connector;    // for StreamKind::Monitor
    MutterSession::Cursor cursor = MutterSession::Cursor::Metadata;

    // Sound ([MS-RDPEA]): blocks of this length, as soon as they are full
    uint32_t audio_block_ms = 10;
    // the format to send in, if the client takes it (else PCM)
    // opus (CELT, low delay): 2.5 ms of look-ahead, far less than a video
    // frame's encode, at a twelfth of PCM's bitrate; PCM to clients without it
    AudioCodec audio_codec = AudioCodec::Opus;
    uint32_t audio_bitrate = 0;  // bit/s for aac, mp3, opus; 0: their default

    // Clipboard ([MS-RDPECLIP]); files from the client are kept below
    // clip_cache_dir while they may still be pasted
    bool clipboard = true;
    // rules for clients that advertise more than they decode (rdp/client_quirks.h);
    // off: every client gets what it advertises (A/B)
    bool client_quirks = true;
    std::string clip_cache_dir;

    // Pipeline
    std::string render_node;  // empty: default_render_node()
    int max_fps = 144;
    // the virtual monitor's refresh rate, and the frame rate, for clients
    // that do not ask for one (rdp/refresh_request.h); at most max_fps
    int refresh_hz = 60;
    uint64_t settle_ns = 4'000'000;  // see PipeWireStream::Config
    bool lift_rate_limit = true;     // see PipeWireStream::Config
    int bands = 0;  // 0: one per encoder engine (default_bands())
    EncoderConfig encoder;
};

class Peer;

class Server
{
public:
    explicit Server(ServerConfig cfg);
    ~Server();

    // Blocks until the listener fails or stop() is called from a signal.
    int run();
    void stop();

    const ServerConfig& config() const { return cfg_; }
    // The desktop's sound output; null: no sound (--no-audio, or none could
    // be made). Set before run().
    void set_audio(AudioSink* sink) { audio_ = sink; }
    AudioSink* audio() const { return audio_; }
    // Called (on a connection's thread) when a connection made a new virtual
    // monitor; set before run().
    void set_on_new_monitor(std::function<void()> f) { on_new_monitor_ = std::move(f); }
    void new_monitor() const
    {
        if (on_new_monitor_)
            on_new_monitor_();
    }

    // Peer activation: the previous active peer is asked to disconnect, and
    // the call waits until it has released its compositor session.
    void set_active(Peer* peer);
    void clear_active(Peer* peer);

    // The desktop the connections show (its D-Bus address). While it is
    // being replaced, desktop_bus() waits for the new one, at most 30 s
    // (empty if it does not come).
    std::string desktop_bus();
    // Ends the active connection with the reason error_info ([MS-RDPBCGR]
    // Set Error Info PDU) and waits until it has let go of the desktop; new
    // connections wait until desktop_ready().
    void end_desktop(uint32_t error_info);
    void desktop_ready(const std::string& bus_address);

    // A headless session's compositor session (and so its virtual monitor)
    // outlives the connection: the next connection at the same desktop
    // size and refresh takes it over, and nothing in the session sees the
    // monitor go and come back (apps redraw otherwise). keep_session()
    // holds a released session (it is stopped instead while the server
    // ends, the desktop is being replaced, or the compositor closed it);
    // take_session() gives it back if the mode and the desktop match, and
    // otherwise stops it (the new connection makes its own) and returns
    // null.
    void keep_session(std::unique_ptr<MutterSession> session, const std::string& bus, int width, int height,
                      int refresh_hz);
    std::unique_ptr<MutterSession> take_session(const std::string& bus, int width, int height, int refresh_hz);

private:
    ServerConfig cfg_;
    AudioSink* audio_ = nullptr;
    std::function<void()> on_new_monitor_;
    void* stop_event_ = nullptr;  // winpr HANDLE
    std::mutex mx_;
    std::condition_variable active_cleared_;
    Peer* active_ = nullptr;
    std::string bus_address_;
    bool desktop_ready_ = true;
    std::condition_variable desktop_cv_;
    // the kept compositor session and what it was made for; stopped
    // outside mx_ (D-Bus calls)
    std::unique_ptr<MutterSession> kept_;
    std::string kept_bus_;
    int kept_width_ = 0, kept_height_ = 0, kept_hz_ = 0;
    bool ending_ = false;  // run() is ending: nothing is kept
    void drop_kept();
};

}  // namespace urdp
