// SPDX-License-Identifier: GPL-3.0-or-later
// One RDP connection: connection sequence, GFX channel, input, and the
// capture pipeline that feeds it.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/server/rdpsnd.h>

#include "audio/audio_codec.h"
#include "audio/audio_ring.h"
#include "capture/mutter_session.h"
#include "clip/clip_thread.h"
#include "pipeline/pipeline.h"
#include "rdp/display_layout.h"
#include "rdp/keymap.h"
#include "rdp/pointer.h"

namespace urdp {

class Server;

class Peer
{
public:
    // Takes ownership of client; runs the connection on a new thread.
    static bool spawn(Server* server, freerdp_peer* client);

    // Any thread: ends the connection; a non-zero error_info is sent as the
    // reason ([MS-RDPBCGR] 2.2.5.1.1, e.g. ERRINFO_LOGOFF_BY_USER).
    void request_disconnect(uint32_t error_info = 0);

private:
    friend struct PeerCallbacks;

    Peer(Server* server, freerdp_peer* client);
    ~Peer();
    void run();
    bool init();
    // After the client info: checks the credentials it sent (no-op with
    // --insecure-no-auth); false refuses the connection with a reason.
    bool authenticate();
    // Tells the client why and ends the connection ([MS-RDPBCGR] 1.3.1.4.2)
    void close_with_reason(uint32_t error_info);
    bool start_session();
    void stop_session();
    bool open_gfx();
    void open_disp();
    void on_monitor_layout(const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU* pdu);
    void apply_resize();
    UINT on_caps_advertise(const RDPGFX_CAPS_ADVERTISE_PDU* pdu);
    void apply_layout();
    void send_frames();
    bool send_frame(const EncodedFrame& f);
    bool send_frame_pdus(const EncodedFrame& f);
    uint64_t send_start_ns_ = 0;
    void send_pointer();

    // sound ([MS-RDPEA], static channel "rdpsnd")
    void open_audio();
    void on_audio_activated();
    void send_audio();
    void close_audio();

    // clipboard ([MS-RDPECLIP], static channel "cliprdr")
    void open_clipboard();
    void close_clipboard();
    bool clip_post(ClipThread::Event e, size_t bytes);

    // input
    void on_key(uint16_t flags, uint8_t code);
    void on_mouse(uint16_t flags, uint16_t x, uint16_t y);
    void on_extended_mouse(uint16_t flags, uint16_t x, uint16_t y);
    void release_all();

    Server* server_;
    freerdp_peer* client_;
    const int socket_;  // client_->sockfd is -1 once its transport took it
    HANDLE vcm_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE frame_event_ = nullptr;
    HANDLE layout_event_ = nullptr;
    HANDLE cursor_event_ = nullptr;
    HANDLE resize_event_ = nullptr;
    RdpgfxServerContext* gfx_ = nullptr;
    bool gfx_opened_ = false;
    std::atomic<bool> caps_confirmed_{false};
    std::atomic<uint32_t> error_info_{0};
    bool activated_ = false;
    // login refused: the reason is sent, the client gets time to read it
    // before the connection is closed (closing a socket with unread data
    // resets it, and the client loses what was still on the way)
    bool refused_ = false;
    // the client advertises AVC444 but decodes it as AVC420 only
    // (rdp/client_quirks.h); set at login, before the GFX caps
    bool avc444_luma_only_ = false;
    uint64_t refused_until_ms_ = 0;
    int last_dvc_state_ = -1;

    // Display control ([MS-RDPEDISP]): the client asks for desktop sizes;
    // only with a virtual monitor, which can take them. The channel runs
    // its own thread; requests reach this thread through resize_event_.
    DispServerContext* disp_ = nullptr;
    bool disp_opened_ = false;
    uint32_t disp_channel_ = 0;
    bool disp_created_ = false;  // the client took the channel
    bool disp_caps_sent_ = false;
    std::mutex resize_mx_;
    std::optional<DesktopSize> pending_resize_;
    // The GFX channel runs its own thread; its callbacks and this thread
    // both send PDUs.
    std::mutex gfx_mx_;

    std::unique_ptr<MutterSession> mutter_;
    std::unique_ptr<Pipeline> pipeline_;
    // what the virtual monitor was made (or resized) for, and on which
    // desktop: the server keeps it for the next connection with this mode
    std::string session_bus_;
    int mode_width_ = 0, mode_height_ = 0, mode_hz_ = 0;
    bool session_ok_ = false;                 // the pipeline started
    std::atomic<bool> stream_failed_{false};  // its stream failed (PW thread)

    // layout from the pipeline (PW thread) to this thread
    struct Layout
    {
        int width = 0;
        int height = 0;
        std::vector<Band> bands;
    };
    std::mutex layout_mx_;
    Layout pending_layout_;
    bool layout_changed_ = false;
    Layout layout_;           // what the client has surfaces for
    std::vector<uint16_t> surfaces_;
    uint16_t next_surface_id_ = 1;

    // pointer shape from the capture thread to this thread; only the newest
    // matters
    std::mutex cursor_mx_;
    std::optional<CursorImage> pending_cursor_;
    std::unique_ptr<PointerCache> pointer_cache_;
    uint32_t pointer_cache_capacity_ = 1;
    int pointer_max_side_ = 96;
    int shown_pointer_ = -2;  // cache index the client shows, -1 hidden, -2 unknown

    // Sound: the sink's blocks go through audio_ring_ (PipeWire thread ->
    // this thread) and leave in blocks of audio_block_frames_, each with the
    // time it was played (Wave2 dwAudioTimeStamp, the same clock as the
    // pictures' Start Frame timestamps).
    RdpsndServerContext* snd_ = nullptr;
    bool snd_tried_ = false;
    bool snd_playing_ = false;
    bool snd_wave2_ = false;  // own blocks in Wave2; else FreeRDP converts (Wave)
    uint16_t snd_format_ = 0;
    uint64_t snd_consumer_ = 0;
    HANDLE audio_event_ = nullptr;
    std::unique_ptr<AudioRing> audio_ring_;
    uint32_t audio_block_frames_ = 480;
    std::vector<int16_t> audio_block_;
    std::unique_ptr<AudioEncoder> audio_encoder_;  // Wave2: our own encoding
    std::vector<uint8_t> audio_encoded_;
    uint64_t audio_delay_ns_ = 0;      // the codec's (AudioEncoder::delay_frames())
    uint64_t snd_encoded_bytes_ = 0;
    // statistics, logged at the end
    uint64_t snd_blocks_ = 0;
    uint64_t snd_confirmed_ = 0;
    uint64_t snd_confirm_ms_sum_ = 0;
    uint64_t snd_confirm_ms_max_ = 0;
    uint64_t snd_sent_at_[256] = {};  // by block number, ms

    // Clipboard: the channel's thread and the desktop's signals post events
    // to clip_ (the bridge's thread), which calls on the channel and on
    // mutter_. clip_mx_ guards the pointer for the posting threads.
    std::unique_ptr<class ClipChannel> clip_channel_;
    std::mutex clip_mx_;
    std::unique_ptr<ClipThread> clip_;
    bool clip_tried_ = false;

    // the client's refresh rhythm (rdp/vsync_channel.h)
    void open_vsync();
    void read_vsync();
    void close_vsync();
    HANDLE vsync_ch_ = nullptr;
    HANDLE vsync_event_ = nullptr;
    bool vsync_tried_ = false;

    // input state
    KeyDecoder keys_;
    bool key_down_[256] = {};
    uint16_t buttons_down_ = 0;
    uint16_t last_x_ = 0;  // the pointer, for trace_latency()
    int wheel_acc_[2] = {0, 0};
};

}  // namespace urdp
