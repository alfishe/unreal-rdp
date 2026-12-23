// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/peer.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <ctime>

#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/codec/audio.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/error.h>
#include <freerdp/input.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>

#include "audio/media_clock.h"
#include "rdp/client_quirks.h"
#include "rdp/clip_channel.h"
#include "auth/pam_auth.h"
#include "rdp/refresh_request.h"
#include "rdp/vsync_channel.h"
#include "rdp/server.h"
#include "util/log.h"
#include "util/rt_priority.h"

namespace urdp {

namespace {

struct PeerContext
{
    rdpContext base;  // must be first
    Peer* peer;
};

// the connection has room for a short message: writing one does not block
bool takes_data(int fd)
{
    pollfd p{fd, POLLOUT, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & (POLLOUT | POLLERR | POLLHUP)) == POLLOUT;
}

Peer* peer_of(rdpContext* ctx) { return reinterpret_cast<PeerContext*>(ctx)->peer; }

// [MS-RDPBCGR] 2.2.1.1.1 requestedProtocols, for the log
std::string protocol_names(uint32_t p)
{
    if (p == 0)
        return "RDP";
    static const std::pair<uint32_t, const char*> names[] = {
        {0x1, "TLS"}, {0x2, "NLA"}, {0x4, "RDSTLS"}, {0x8, "NLA-EX"}, {0x10, "AAD"}};
    std::string out;
    for (const auto& [bit, name] : names)
        if (p & bit)
            out += (out.empty() ? "" : "+") + std::string(name);
    if (p & ~0x1Fu)
        out += (out.empty() ? "" : "+") + std::string("0x") + std::to_string(p & ~0x1Fu);
    return out;
}

// after a refused login: how long the client gets to read the reason and
// close the connection itself
constexpr uint64_t kRefusedLingerMs = 3000;

}  // namespace

// C callbacks registered with FreeRDP; they forward to the Peer.
struct PeerCallbacks
{
    static BOOL post_connect(freerdp_peer* client)
    {
        rdpSettings* s = client->context->settings;
        LOG_INFO("client %s asks for %ux%u, GFX %s", client->hostname,
                 freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
                 freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight),
                 freerdp_settings_get_bool(s, FreeRDP_SupportGraphicsPipeline) ? "yes" : "no");
        LOG_INFO("client build %u, name %s, OS %u.%u",
                 freerdp_settings_get_uint32(s, FreeRDP_ClientBuild),
                 freerdp_settings_get_string(s, FreeRDP_ClientHostname)
                     ? freerdp_settings_get_string(s, FreeRDP_ClientHostname) : "?",
                 freerdp_settings_get_uint32(s, FreeRDP_OsMajorType),
                 freerdp_settings_get_uint32(s, FreeRDP_OsMinorType));
        if (!freerdp_settings_get_bool(s, FreeRDP_SupportGraphicsPipeline)) {
            LOG_ERR("client does not support the graphics pipeline (RDPEGFX)");
            return FALSE;
        }
        Peer* p = peer_of(client->context);
        p->avc444_luma_only_ = p->server_->config().client_quirks &&
                               client_avc444_luma_only(freerdp_settings_get_uint32(s, FreeRDP_OsMajorType));
        // refused: stay connected (without a session) until the client has
        // read why, see Peer::run
        return p->authenticate() || p->refused_ ? TRUE : FALSE;
    }

    static BOOL activate(freerdp_peer* client)
    {
        Peer* p = peer_of(client->context);
        if (p->refused_)
            return TRUE;  // login refused: no session
        if (p->activated_)
            return TRUE;  // reactivation after a deactivate-all
        p->activated_ = true;
        return p->start_session() ? TRUE : FALSE;
    }

    static BOOL keyboard(rdpInput* input, UINT16 flags, UINT8 code)
    {
        peer_of(input->context)->on_key(flags, code);
        return TRUE;
    }

    static BOOL unicode_keyboard(rdpInput*, UINT16, UINT16 code)
    {
        LOG_WARN("unicode key 0x%04x ignored", code);
        return TRUE;
    }

    static BOOL synchronize(rdpInput*, UINT32) { return TRUE; }

    static BOOL mouse(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
    {
        peer_of(input->context)->on_mouse(flags, x, y);
        return TRUE;
    }

    static BOOL extended_mouse(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
    {
        peer_of(input->context)->on_extended_mouse(flags, x, y);
        return TRUE;
    }

    static BOOL suppress_output(rdpContext* ctx, BYTE allow, const RECTANGLE_16*)
    {
        Peer* p = peer_of(ctx);
        if (p->pipeline_)
            p->pipeline_->set_output_enabled(allow != 0 && p->caps_confirmed_);
        return TRUE;
    }

    static BOOL refresh_rect(rdpContext* ctx, BYTE, const RECTANGLE_16*)
    {
        Peer* p = peer_of(ctx);
        if (p->pipeline_)
            p->pipeline_->request_refresh();
        return TRUE;
    }

    static UINT caps_advertise(RdpgfxServerContext* gfx, const RDPGFX_CAPS_ADVERTISE_PDU* pdu)
    {
        return static_cast<Peer*>(gfx->custom)->on_caps_advertise(pdu);
    }

    static UINT frame_ack(RdpgfxServerContext* gfx, const RDPGFX_FRAME_ACKNOWLEDGE_PDU* pdu)
    {
        Peer* p = static_cast<Peer*>(gfx->custom);
        if (!p->pipeline_)
            return CHANNEL_RC_OK;
        p->pipeline_->set_acks_suspended(pdu->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT);
        p->pipeline_->on_ack(pdu->frameId);
        return CHANNEL_RC_OK;
    }

    static UINT qoe_ack(RdpgfxServerContext* gfx, const RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU* pdu)
    {
        Peer* p = static_cast<Peer*>(gfx->custom);
        if (p->pipeline_)
            p->pipeline_->on_qoe(pdu->frameId, pdu->timestamp, pdu->timeDiffSE, pdu->timeDiffEDR);
        return CHANNEL_RC_OK;
    }

    static UINT monitor_layout(DispServerContext* disp, const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU* pdu)
    {
        static_cast<Peer*>(disp->custom)->on_monitor_layout(pdu);
        return CHANNEL_RC_OK;
    }

    static BOOL disp_channel_id(DispServerContext* disp, UINT32 id)
    {
        static_cast<Peer*>(disp->custom)->disp_channel_ = id;
        return TRUE;
    }

    // On this connection's thread, while the channel manager is checked.
    static BOOL dvc_created(void* user, UINT32 id, INT32 status)
    {
        auto* p = static_cast<Peer*>(user);
        if (p->disp_opened_ && id == p->disp_channel_) {
            if (status >= 0)
                p->disp_created_ = true;
            else
                LOG_INFO("client refused display control (0x%08x)", static_cast<uint32_t>(status));
        }
        return TRUE;
    }

    static DWORD WINAPI thread_main(LPVOID arg)
    {
        auto* p = static_cast<Peer*>(arg);
        p->run();
        delete p;
        return 0;
    }
};

bool Peer::spawn(Server* server, freerdp_peer* client)
{
    auto* p = new Peer(server, client);
    HANDLE t = CreateThread(nullptr, 0, PeerCallbacks::thread_main, p, 0, nullptr);
    if (!t) {
        delete p;
        return false;
    }
    (void)CloseHandle(t);
    return true;
}

Peer::Peer(Server* server, freerdp_peer* client) : server_(server), client_(client), socket_(client->sockfd)
{
    stop_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    frame_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    layout_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    cursor_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    resize_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    audio_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
}

Peer::~Peer()
{
    (void)CloseHandle(stop_event_);
    (void)CloseHandle(frame_event_);
    (void)CloseHandle(layout_event_);
    (void)CloseHandle(cursor_event_);
    (void)CloseHandle(resize_event_);
    (void)CloseHandle(audio_event_);
}

void Peer::request_disconnect(uint32_t error_info)
{
    if (error_info)
        error_info_ = error_info;
    (void)SetEvent(stop_event_);
}

bool Peer::init()
{
    const ServerConfig& cfg = server_->config();
    client_->ContextSize = sizeof(PeerContext);
    client_->ContextNew = [](freerdp_peer*, rdpContext*) -> BOOL { return TRUE; };
    client_->ContextFree = [](freerdp_peer*, rdpContext*) {};
    if (!freerdp_peer_context_new(client_)) {
        LOG_ERR("cannot create the connection context");
        return false;
    }
    reinterpret_cast<PeerContext*>(client_->context)->peer = this;

    rdpSettings* s = client_->context->settings;
    rdpPrivateKey* key = freerdp_key_new_from_file_enc(cfg.key_file.c_str(), nullptr);
    if (!key || !freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerRsaKey, key, 1)) {
        LOG_ERR("cannot load key %s", cfg.key_file.c_str());
        return false;
    }
    rdpCertificate* cert = freerdp_certificate_new_from_file(cfg.cert_file.c_str());
    if (!cert || !freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerCertificate, cert, 1)) {
        LOG_ERR("cannot load certificate %s", cfg.cert_file.c_str());
        return false;
    }
    const bool ok =
        freerdp_settings_set_bool(s, FreeRDP_RdpSecurity, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_TlsSecurity, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_NlaSecurity, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_ExtSecurity, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_RdstlsSecurity, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_AadSecurity, FALSE) &&
        freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, 32) &&
        freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_GfxH264, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_GfxAVC444v2, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE) &&
        freerdp_settings_set_bool(s, FreeRDP_FrameMarkerCommandEnabled, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_SurfaceFrameMarkerEnabled, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_RefreshRect, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_SuppressOutput, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_HasExtendedMouseEvent, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_HasHorizontalWheel, TRUE) &&
        freerdp_settings_set_bool(s, FreeRDP_UnicodeInput, TRUE) &&
        freerdp_settings_set_uint32(s, FreeRDP_PointerCacheSize, 25) &&
        freerdp_settings_set_uint32(s, FreeRDP_ColorPointerCacheSize, 25) &&
        freerdp_settings_set_uint32(s, FreeRDP_LargePointerFlag,
                                    LARGE_POINTER_FLAG_96x96 | LARGE_POINTER_FLAG_384x384) &&
        freerdp_settings_set_uint32(s, FreeRDP_MultifragMaxRequestSize, 0xFFFFFF);
    if (!ok) {
        LOG_ERR("cannot apply connection settings");
        return false;
    }

    client_->PostConnect = PeerCallbacks::post_connect;
    client_->Activate = PeerCallbacks::activate;
    rdpInput* in = client_->context->input;
    in->KeyboardEvent = PeerCallbacks::keyboard;
    in->UnicodeKeyboardEvent = PeerCallbacks::unicode_keyboard;
    in->SynchronizeEvent = PeerCallbacks::synchronize;
    in->MouseEvent = PeerCallbacks::mouse;
    in->ExtendedMouseEvent = PeerCallbacks::extended_mouse;
    rdpUpdate* up = client_->context->update;
    up->SuppressOutput = PeerCallbacks::suppress_output;
    up->RefreshRect = PeerCallbacks::refresh_rect;

    if (!client_->Initialize(client_)) {
        LOG_ERR("cannot initialize the connection");
        return false;
    }
    vcm_ = WTSOpenServerA(reinterpret_cast<LPSTR>(client_->context));
    if (!vcm_ || vcm_ == INVALID_HANDLE_VALUE) {
        LOG_ERR("cannot open the virtual channel manager");
        return false;
    }
    gfx_ = rdpgfx_server_context_new(vcm_);
    if (!gfx_) {
        LOG_ERR("cannot create the graphics pipeline context");
        return false;
    }
    gfx_->rdpcontext = client_->context;
    gfx_->custom = this;
    gfx_->CapsAdvertise = PeerCallbacks::caps_advertise;
    gfx_->FrameAcknowledge = PeerCallbacks::frame_ack;
    gfx_->QoeFrameAcknowledge = PeerCallbacks::qoe_ack;

    if (cfg.stream_kind == MutterSession::StreamKind::VirtualMonitor && cfg.display_control) {
        disp_ = disp_server_context_new(vcm_);
        if (!disp_) {
            LOG_ERR("cannot create the display control context");
            return false;
        }
        disp_->rdpcontext = client_->context;
        disp_->custom = this;
        disp_->MaxNumMonitors = 1;
        disp_->MaxMonitorAreaFactorA = kMaxMonitorSize;
        disp_->MaxMonitorAreaFactorB = kMaxMonitorSize;
        disp_->DispMonitorLayout = PeerCallbacks::monitor_layout;
        disp_->ChannelIdAssigned = PeerCallbacks::disp_channel_id;
        WTSVirtualChannelManagerSetDVCCreationCallback(vcm_, PeerCallbacks::dvc_created, this);
    }
    return true;
}

void Peer::run()
{
    LOG_INFO("connection from %s", client_->hostname);
    // this thread sends the sound blocks (and the frames): ahead of other
    // work on a loaded host. A lower nice, not realtime: sending a large
    // frame may keep it busy longer than rtkit's realtime limit allows
    {
        std::string err;
        if (make_thread_high_priority(current_tid(), -11, &err))
            LOG_INFO("connection thread at nice -11 (rtkit)");
        else
            LOG_WARN("connection thread stays at normal priority: %s", err.c_str());
    }
    if (init()) {
        while (true) {
            HANDLE handles[MAXIMUM_WAIT_OBJECTS];
            DWORD n = client_->GetEventHandles(client_, handles, 32);
            if (n == 0)
                break;
            handles[n++] = WTSVirtualChannelManagerGetEventHandle(vcm_);
            handles[n++] = stop_event_;
            handles[n++] = frame_event_;
            handles[n++] = layout_event_;
            handles[n++] = cursor_event_;
            handles[n++] = resize_event_;
            handles[n++] = audio_event_;
            if (snd_)
                handles[n++] = rdpsnd_server_get_event_handle(snd_);
            if (vsync_event_)
                handles[n++] = vsync_event_;
            if (WaitForMultipleObjects(n, handles, FALSE, refused_ ? 200 : INFINITE) == WAIT_FAILED)
                break;
            if (refused_ && GetTickCount64() >= refused_until_ms_) {
                LOG_INFO("refused client did not close the connection, closing it");
                break;
            }
            if (WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) {
                const uint32_t why = error_info_;
                if (!why)
                    LOG_INFO("disconnecting");
                else if (why == ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION)
                    LOG_INFO("replaced by a new connection");
                else
                    LOG_INFO("disconnecting, reason 0x%08x", why);
                // Deactivate All, Set Error Info, Disconnect Provider
                // Ultimatum: the client knows why it was disconnected. Not
                // to a client that takes nothing any more (its network is
                // gone): the write would hold up the connection that waits
                // for this one's place
                if (why && activated_ && takes_data(socket_))
                    close_with_reason(why);
                break;
            }
            if (!client_->CheckFileDescriptor(client_))
                break;
            // The channel manager opens drdynvc on its first check; doing
            // that before activation sends the capability request too early
            // and the client drops it.
            if (activated_ && !WTSVirtualChannelManagerCheckFileDescriptor(vcm_))
                break;
            if (activated_ && !gfx_opened_) {
                const bool joined =
                    WTSVirtualChannelManagerIsChannelJoined(vcm_, DRDYNVC_SVC_CHANNEL_NAME);
                const BYTE state = WTSVirtualChannelManagerGetDrdynvcState(vcm_);
                if (static_cast<int>(state) != last_dvc_state_) {
                    LOG_INFO("dynamic channels: joined %d, state %d", joined, state);
                    last_dvc_state_ = state;
                }
                if (joined && state == DRDYNVC_STATE_READY && !open_gfx())
                    break;
            }
            if (gfx_opened_ && disp_ && !disp_opened_)
                open_disp();
            if (activated_ && pipeline_ && !snd_tried_)
                open_audio();
            if (activated_ && mutter_ && !clip_tried_)
                open_clipboard();
            if (activated_ && pipeline_ && !vsync_tried_)
                open_vsync();
            if (vsync_event_ && WaitForSingleObject(vsync_event_, 0) == WAIT_OBJECT_0)
                read_vsync();
            if (snd_ && WaitForSingleObject(rdpsnd_server_get_event_handle(snd_), 0) == WAIT_OBJECT_0) {
                const UINT rc = rdpsnd_server_handle_messages(snd_);
                if (rc != CHANNEL_RC_OK && rc != ERROR_NO_DATA) {
                    LOG_WARN("sound channel: error 0x%08x, no more sound", rc);
                    close_audio();
                }
            }
            if (WaitForSingleObject(audio_event_, 0) == WAIT_OBJECT_0) {
                (void)ResetEvent(audio_event_);
                send_audio();
            }
            if (disp_created_ && !disp_caps_sent_) {
                disp_caps_sent_ = true;
                if (disp_->DisplayControlCaps(disp_) == CHANNEL_RC_OK)
                    LOG_INFO("display control open");
                else
                    LOG_WARN("cannot send the display control capabilities");
            }
            if (WaitForSingleObject(resize_event_, 0) == WAIT_OBJECT_0) {
                (void)ResetEvent(resize_event_);
                apply_resize();
            }
            if (WaitForSingleObject(layout_event_, 0) == WAIT_OBJECT_0) {
                (void)ResetEvent(layout_event_);
                apply_layout();
            }
            if (activated_ && WaitForSingleObject(cursor_event_, 0) == WAIT_OBJECT_0) {
                (void)ResetEvent(cursor_event_);
                send_pointer();
            }
            if (WaitForSingleObject(frame_event_, 0) == WAIT_OBJECT_0) {
                (void)ResetEvent(frame_event_);
                send_frames();
            }
        }
    }
    LOG_INFO("connection from %s closed", client_->hostname);
    close_vsync();
    close_clipboard();
    close_audio();
    stop_session();
    server_->clear_active(this);
    if (disp_) {
        if (disp_opened_)
            (void)disp_->Close(disp_);
        disp_server_context_free(disp_);
    }
    if (gfx_) {
        if (gfx_opened_)
            (void)gfx_->Close(gfx_);
        rdpgfx_server_context_free(gfx_);
    }
    if (vcm_ && vcm_ != INVALID_HANDLE_VALUE)
        WTSCloseServer(vcm_);
    if (client_->context) {
        client_->Disconnect(client_);
        freerdp_peer_context_free(client_);
    }
    freerdp_peer_free(client_);
}

void Peer::close_with_reason(uint32_t error_info)
{
    // Set Error Info first: after Deactivate All a FreeRDP client waits for
    // a Demand Active and skips it, and then reads the Disconnect Provider
    // Ultimatum as "logged off by the user"
    freerdp_set_error_info(client_->context->rdp, error_info);
    (void)freerdp_send_error_info(client_->context->rdp);
    // Deactivate All, Set Error Info again, Disconnect Provider Ultimatum
    (void)client_->Close(client_);
}

bool Peer::authenticate()
{
    const ServerConfig& cfg = server_->config();
    rdpSettings* s = client_->context->settings;
    auto get = [s](FreeRDP_Settings_Keys_String key) {
        const char* v = freerdp_settings_get_string(s, key);
        return std::string(v ? v : "");
    };
    LOG_INFO("security: client offers %s, using %s",
             protocol_names(freerdp_settings_get_uint32(s, FreeRDP_RequestedProtocols)).c_str(),
             protocol_names(freerdp_settings_get_uint32(s, FreeRDP_SelectedProtocol)).c_str());
    Credentials c{get(FreeRDP_Username), get(FreeRDP_Domain), get(FreeRDP_Password)};
    // the password is not needed again: do not keep it in the settings
    if (const char* pw = freerdp_settings_get_string(s, FreeRDP_Password))
        memset(const_cast<char*>(pw), 0, strlen(pw));
    (void)freerdp_settings_set_string(s, FreeRDP_Password, nullptr);
    if (cfg.allow_no_auth) {
        wipe(c.password);
        return true;
    }
    PamAuthenticator pam(cfg.pam_service, cfg.pam_confdir);
    const AuthOutcome o = urdp::authenticate(c, pam, current_user());
    wipe(c.password);
    if (o.result == AuthResult::Ok) {
        LOG_INFO("user %s logged in from %s", o.user.c_str(), client_->hostname);
        return true;
    }
    LOG_WARN("login refused from %s, user '%s': %s%s%s", client_->hostname, o.user.c_str(),
             auth_result_name(o.result), o.detail.empty() ? "" : ": ", o.detail.c_str());
    close_with_reason(ERRINFO_SERVER_DENIED_CONNECTION);
    refused_ = true;
    refused_until_ms_ = GetTickCount64() + kRefusedLingerMs;
    return false;
}

bool Peer::start_session()
{
    const ServerConfig& cfg = server_->config();
    rdpSettings* s = client_->context->settings;

    // before taking over: while the desktop is being replaced this waits
    // for the new one
    const std::string bus = server_->desktop_bus();
    if (bus.empty() && !cfg.bus_address.empty()) {
        LOG_ERR("no desktop to show");
        return false;
    }
    Pipeline::Config pc;
    pc.render_node = cfg.render_node;
    pc.width = static_cast<int>(freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth));
    pc.height = static_cast<int>(freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight));
    {
        // the monitor at the client display's refresh, and frames sent at
        // that rate: a headless monitor draws faster than its refresh, and
        // more frames than the display shows reach the screen one or two
        // apart, an uneven step (rdp/refresh_request.h)
        const int asked = requested_refresh([this](const char* n) { return WTSIsChannelJoinedByName(client_, n) != 0; });
        pc.max_fps = monitor_refresh(asked, cfg.refresh_hz, cfg.max_fps);
        if (asked)
            LOG_INFO("the client asks for a %d Hz monitor: %d Hz", asked, pc.max_fps);
        else
            LOG_INFO("monitor refresh %d Hz (the client asks for none)", pc.max_fps);
    }
    pc.settle_ns = cfg.settle_ns;
    pc.lift_rate_limit = cfg.lift_rate_limit;
    pc.virtual_monitor = cfg.stream_kind == MutterSession::StreamKind::VirtualMonitor;

    server_->set_active(this);
    MutterSession::Config mc;
    mc.bus_address = bus;
    mc.kind = cfg.stream_kind;
    mc.connector = cfg.connector;
    mc.cursor = cfg.cursor;
    if (cfg.clipboard) {
        mc.on_selection_owner = [this](const std::vector<std::string>& mimes, bool ours) {
            clip_post([mimes, ours](ClipBridge& b) { b.desktop_owner_changed(mimes, ours); }, 0);
        };
        mc.on_selection_transfer = [this](const std::string& mime, uint32_t serial) {
            if (!clip_post([mime, serial](ClipBridge& b) { b.desktop_transfer(mime, serial); }, 0))
                LOG_WARN("clipboard: a paste of %s not answered", mime.c_str());
        };
    }
    session_bus_ = bus;
    mode_width_ = pc.width;
    mode_height_ = pc.height;
    mode_hz_ = pc.max_fps;
    // the previous connection's virtual monitor if it has this mode
    if (pc.virtual_monitor)
        mutter_ = server_->take_session(bus, pc.width, pc.height, pc.max_fps);
    if (mutter_) {
        LOG_INFO("virtual monitor %dx%d at %d Hz taken over from the previous connection", pc.width, pc.height,
                 pc.max_fps);
        mutter_->rebind(mc.on_selection_owner, mc.on_selection_transfer, [this] { request_disconnect(); });
    } else {
        mutter_ = std::make_unique<MutterSession>();
        if (!mutter_->start(mc, [this] { request_disconnect(); }))
            return false;
        if (pc.virtual_monitor)
            server_->new_monitor();
    }
    pc.node = mutter_->pipewire_node();
    pipeline_ = std::make_unique<Pipeline>();
    pc.bands = cfg.bands;
    pc.encoder = cfg.encoder;
    pc.encoder.fps = pc.max_fps;
    Pipeline::Handlers h;
    h.on_layout = [this](int w, int hgt, const std::vector<Band>& bands) {
        {
            std::lock_guard lk(layout_mx_);
            pending_layout_ = {w, hgt, bands};
            layout_changed_ = true;
        }
        (void)SetEvent(layout_event_);
    };
    h.on_frame_ready = [this] { (void)SetEvent(frame_event_); };
    h.on_cursor = [this](const CursorMeta& m) {
        if (!m.has_image)
            return;  // position only: the client moves its pointer itself
        {
            std::lock_guard lk(cursor_mx_);
            pending_cursor_ = m.image;
        }
        (void)SetEvent(cursor_event_);
    };

    // What the client said it can hold ([MS-RDPBCGR] 2.2.7.1.5, 2.2.7.2.7)
    const uint32_t cache = std::max(freerdp_settings_get_uint32(s, FreeRDP_PointerCacheSize),
                                    freerdp_settings_get_uint32(s, FreeRDP_ColorPointerCacheSize));
    pointer_cache_capacity_ = std::clamp<uint32_t>(cache, 1, 25);
    pointer_cache_ = std::make_unique<PointerCache>(pointer_cache_capacity_);
    pointer_max_side_ =
        (freerdp_settings_get_uint32(s, FreeRDP_LargePointerFlag) & LARGE_POINTER_FLAG_384x384) ? 384 : 96;
    LOG_INFO("pointer cache %u, largest pointer %d", cache, pointer_max_side_);
    h.on_error = [this] {
        stream_failed_ = true;
        request_disconnect();
    };
    session_ok_ = pipeline_->start(pc, std::move(h));
    return session_ok_;
}

void Peer::stop_session()
{
    release_all();
    if (pipeline_)
        pipeline_->stop();
    pipeline_.reset();
    // a headless session's monitor waits for the next connection, unless
    // this one never streamed or its stream failed
    if (mutter_ && session_ok_ && !stream_failed_ &&
        server_->config().stream_kind == MutterSession::StreamKind::VirtualMonitor) {
        mutter_->release();
        server_->keep_session(std::move(mutter_), session_bus_, mode_width_, mode_height_, mode_hz_);
    }
    if (mutter_)
        mutter_->stop();
    mutter_.reset();
}

bool Peer::open_gfx()
{
    if (!gfx_->Open(gfx_)) {
        LOG_ERR("cannot open the graphics pipeline channel");
        return false;
    }
    gfx_opened_ = true;
    return true;
}

void Peer::open_disp()
{
    disp_opened_ = true;  // tried once; a client without it still works
    if (disp_->Open(disp_) != CHANNEL_RC_OK)
        LOG_WARN("cannot open the display control channel");
}

// On the display control channel's thread.
void Peer::on_monitor_layout(const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU* pdu)
{
    std::vector<MonitorRequest> monitors;
    for (UINT32 i = 0; i < pdu->NumMonitors; i++) {
        const DISPLAY_CONTROL_MONITOR_LAYOUT& m = pdu->Monitors[i];
        monitors.push_back({m.Flags, m.Left, m.Top, m.Width, m.Height});
    }
    const std::optional<DesktopSize> size = desktop_size_for(monitors);
    if (!size) {
        LOG_WARN("monitor layout ignored: no usable monitor size (%u monitors)", pdu->NumMonitors);
        return;
    }
    {
        std::lock_guard lk(resize_mx_);
        pending_resize_ = size;
    }
    (void)SetEvent(resize_event_);
}

void Peer::apply_resize()
{
    std::optional<DesktopSize> size;
    {
        std::lock_guard lk(resize_mx_);
        size.swap(pending_resize_);
    }
    if (!size || !pipeline_)
        return;
    LOG_INFO("client asks for %dx%d", size->width, size->height);
    pipeline_->resize(size->width, size->height);
    mode_width_ = size->width;  // what a kept monitor is compared by
    mode_height_ = size->height;
}

UINT Peer::on_caps_advertise(const RDPGFX_CAPS_ADVERTISE_PDU* pdu)
{
    // Newest version first. 8.1 needs the AVC420 flag, 10.x must not have
    // AVC disabled; 8.0 has no H.264 at all.
    static const uint32_t preferred[] = {
        RDPGFX_CAPVERSION_107, RDPGFX_CAPVERSION_106, RDPGFX_CAPVERSION_105,
        RDPGFX_CAPVERSION_104, RDPGFX_CAPVERSION_103, RDPGFX_CAPVERSION_102,
        RDPGFX_CAPVERSION_101, RDPGFX_CAPVERSION_10,  RDPGFX_CAPVERSION_81,
    };
    for (uint32_t version : preferred) {
        for (UINT16 i = 0; i < pdu->capsSetCount; i++) {
            const RDPGFX_CAPSET& cs = pdu->capsSets[i];
            if (cs.version != version)
                continue;
            const bool h264 = version == RDPGFX_CAPVERSION_81
                                  ? (cs.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED) != 0
                                  : (cs.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED) == 0;
            if (!h264)
                continue;
            RDPGFX_CAPSET confirm = cs;
            RDPGFX_CAPS_CONFIRM_PDU cc{};
            cc.capsSet = &confirm;
            UINT rc;
            {
                std::lock_guard lk(gfx_mx_);
                rc = gfx_->CapsConfirm(gfx_, &cc);
            }
            if (rc != CHANNEL_RC_OK)
                return rc;
            // AVC444 (both versions) comes with 10.x ([MS-RDPEGFX] 2.2.3.1): a
            // client that advertises it asks for it, the server's --avc444
            // decides whether it is used; clients that decode it as AVC420
            // only (rdp/client_quirks.h) get AVC420
            const bool avc444 = version != RDPGFX_CAPVERSION_81 &&
                                server_->config().encoder.avc444 != EncoderConfig::Avc444::Off &&
                                !avc444_luma_only_;
            LOG_INFO("GFX caps version 0x%08x flags 0x%x confirmed, %s%s", version, cs.flags,
                     avc444 ? (server_->config().encoder.avc444 == EncoderConfig::Avc444::V2 ? "AVC444v2" : "AVC444")
                            : "AVC420",
                     avc444_luma_only_ ? " (the client decodes AVC444 as luma only)" : "");
            if (pipeline_)
                pipeline_->set_avc444(avc444);
            caps_confirmed_ = true;
            {
                // surfaces are created on the connection thread
                std::lock_guard lk(layout_mx_);
                layout_changed_ = layout_changed_ || pending_layout_.width > 0;
            }
            (void)SetEvent(layout_event_);
            return CHANNEL_RC_OK;
        }
    }
    LOG_ERR("client offers no GFX version with H.264");
    request_disconnect();
    return CHANNEL_RC_OK;
}

void Peer::apply_layout()
{
    if (!caps_confirmed_ || !pipeline_)
        return;
    Layout next;
    {
        std::lock_guard lk(layout_mx_);
        if (!layout_changed_)
            return;
        layout_changed_ = false;
        next = pending_layout_;
    }
    std::lock_guard gl(gfx_mx_);
    for (uint16_t id : surfaces_) {
        RDPGFX_DELETE_SURFACE_PDU del{id};
        (void)gfx_->DeleteSurface(gfx_, &del);
    }
    surfaces_.clear();

    MONITOR_DEF mon{};
    mon.left = 0;
    mon.top = 0;
    mon.right = next.width - 1;
    mon.bottom = next.height - 1;
    mon.flags = MONITOR_PRIMARY;
    RDPGFX_RESET_GRAPHICS_PDU reset{};
    reset.width = static_cast<UINT32>(next.width);
    reset.height = static_cast<UINT32>(next.height);
    reset.monitorCount = 1;
    reset.monitorDefArray = &mon;
    if (gfx_->ResetGraphics(gfx_, &reset) != CHANNEL_RC_OK) {
        request_disconnect();
        return;
    }
    for (const Band& b : next.bands) {
        const uint16_t id = next_surface_id_++;
        RDPGFX_CREATE_SURFACE_PDU cs{};
        cs.surfaceId = id;
        cs.width = static_cast<UINT16>(b.width);
        cs.height = static_cast<UINT16>(b.height);
        cs.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
        RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map{};
        map.surfaceId = id;
        map.outputOriginX = static_cast<UINT32>(b.x);
        map.outputOriginY = static_cast<UINT32>(b.y);
        if (gfx_->CreateSurface(gfx_, &cs) != CHANNEL_RC_OK ||
            gfx_->MapSurfaceToOutput(gfx_, &map) != CHANNEL_RC_OK) {
            request_disconnect();
            return;
        }
        surfaces_.push_back(id);
    }
    layout_ = next;
    LOG_INFO("desktop %dx%d as %zu surfaces", next.width, next.height, surfaces_.size());
    pipeline_->set_output_enabled(true);
}

void Peer::send_frames()
{
    if (!pipeline_)
        return;
    EncodedFrame f;
    while (pipeline_->pop_frame(&f)) {
        if ((!caps_confirmed_ || f.bands.size() != surfaces_.size() || !send_frame(f)) && !f.aux)
            pipeline_->on_ack(f.frame_id);  // never reached the client
    }
}

// debug: every frame sent (URDP_FRAME_LOG=path), CLOCK_MONOTONIC ns:
// id aux drawn(compositor) copied(to the encoder) encoded sending sent bytes
static FILE* frame_log()
{
    static FILE* f = [] {
        const char* path = std::getenv("URDP_FRAME_LOG");
        FILE* fp = path ? std::fopen(path, "w") : nullptr;
        if (fp)
            std::setvbuf(fp, nullptr, _IOLBF, 1 << 16);
        return fp;
    }();
    return f;
}

bool Peer::send_frame(const EncodedFrame& f)
{
    const bool ok = send_frame_pdus(f);
    if (FILE* log = frame_log(); log && !f.bands.empty()) {
        uint64_t copy = UINT64_MAX, done = 0;
        size_t bytes = 0;
        for (const EncodedPicture& b : f.bands) {
            copy = std::min(copy, b.copy_ns);
            done = std::max(done, b.done_ns);
            bytes += b.data.size() + b.aux.size();
        }
        std::fprintf(log, "F %u %d %llu %llu %llu %llu %llu %zu\n", f.frame_id, f.aux ? 1 : 0,
                     static_cast<unsigned long long>(f.bands[0].capture_ns), static_cast<unsigned long long>(copy),
                     static_cast<unsigned long long>(done), static_cast<unsigned long long>(send_start_ns_),
                     static_cast<unsigned long long>(monotonic_now_ns()), bytes);
    }
    return ok;
}

bool Peer::send_frame_pdus(const EncodedFrame& f)
{
    send_start_ns_ = monotonic_now_ns();
    std::lock_guard gl(gfx_mx_);
    RDPGFX_START_FRAME_PDU start{};
    // when the compositor drew it, on the clock of the sound's timestamps
    const uint64_t drawn = !f.bands.empty() && f.bands[0].capture_ns ? f.bands[0].capture_ns : monotonic_now_ns();
    start.timestamp = pack_gfx_timestamp(ms_of_day(drawn));
    const uint32_t frame_id = f.aux ? f.frame_id | kAuxFrameBit : f.frame_id;
    start.frameId = frame_id;
    if (gfx_->StartFrame(gfx_, &start) != CHANNEL_RC_OK)
        return false;
    const int qp = std::clamp(server_->config().encoder.qp, 0, 51);
    for (size_t i = 0; i < f.bands.size(); i++) {
        const EncodedPicture& pic = f.bands[i];
        const Band& b = layout_.bands[i];
        RECTANGLE_16 rect{0, 0, static_cast<UINT16>(b.width), static_cast<UINT16>(b.height)};
        RDPGFX_H264_QUANT_QUALITY quant{};
        quant.qp = static_cast<BYTE>(qp);
        quant.qualityVal = 100;
        RDPGFX_AVC420_BITMAP_STREAM avc{};
        avc.meta.numRegionRects = 1;
        avc.meta.regionRects = &rect;
        avc.meta.quantQualityVals = &quant;
        avc.data = const_cast<BYTE*>(pic.data.data());
        avc.length = static_cast<UINT32>(pic.data.size());
        // AVC444, the same region for the views: both in one command (LC 0),
        // or split: the main view (LC 1), its auxiliary one after (LC 2, in
        // the first bitstream); a refine: the auxiliary view of a frame that
        // went without it (LC 2)
        RDPGFX_AVC444_BITMAP_STREAM avc444{};
        const bool with_aux = pic.part != EncodedPicture::Part::All || !pic.aux.empty();
        if (with_aux) {
            using Part = EncodedPicture::Part;
            avc444.LC = pic.part == Part::Main ? 1 : pic.part == Part::Aux || pic.part == Part::Refine ? 2 : 0;
            if (avc444.LC == 2) {
                avc.data = const_cast<BYTE*>(pic.aux.data());
                avc.length = static_cast<UINT32>(pic.aux.size());
            }
            avc444.bitstream[0] = avc;
            if (avc444.LC == 0) {
                avc444.bitstream[1] = avc;
                avc444.bitstream[1].data = const_cast<BYTE*>(pic.aux.data());
                avc444.bitstream[1].length = static_cast<UINT32>(pic.aux.size());
            }
            // the first bitstream's size as written: the region count, its
            // rectangle and quality, the H.264 ([MS-RDPEGFX] 2.2.4.6)
            avc444.cbAvc420EncodedBitstream1 = 4 + 8 + 2 + avc.length;
        }
        RDPGFX_SURFACE_COMMAND cmd{};
        cmd.surfaceId = surfaces_[i];
        cmd.codecId = !with_aux ? RDPGFX_CODECID_AVC420 : pic.aux_v2 ? RDPGFX_CODECID_AVC444v2 : RDPGFX_CODECID_AVC444;
        cmd.format = PIXEL_FORMAT_BGRX32;
        cmd.left = 0;
        cmd.top = 0;
        cmd.right = static_cast<UINT32>(b.width);
        cmd.bottom = static_cast<UINT32>(b.height);
        cmd.width = cmd.right;
        cmd.height = cmd.bottom;
        cmd.extra = with_aux ? static_cast<void*>(&avc444) : static_cast<void*>(&avc);
        if (gfx_->SurfaceCommand(gfx_, &cmd) != CHANNEL_RC_OK)
            return false;
    }
    RDPGFX_END_FRAME_PDU end{};
    end.frameId = frame_id;
    return gfx_->EndFrame(gfx_, &end) == CHANNEL_RC_OK;
}

void Peer::send_pointer()
{
    std::optional<CursorImage> img;
    {
        std::lock_guard lk(cursor_mx_);
        img.swap(pending_cursor_);
    }
    if (!img || !pointer_cache_)
        return;
    rdpContext* ctx = client_->context;
    rdpPointerUpdate* up = ctx->update->pointer;
    if (!img->visible()) {
        if (shown_pointer_ == -1)
            return;
        POINTER_SYSTEM_UPDATE sys{SYSPTR_NULL};
        if (up->PointerSystem(ctx, &sys))
            shown_pointer_ = -1;
        return;
    }
    RdpPointer p = rdp_pointer(*img, pointer_max_side_);
    const PointerCache::Slot slot = pointer_cache_->use(p);
    if (slot.hit) {
        if (shown_pointer_ == slot.index)
            return;
        POINTER_CACHED_UPDATE cached{slot.index};
        if (up->PointerCached(ctx, &cached))
            shown_pointer_ = slot.index;
        return;
    }
    bool ok;
    if (p.width <= 96 && p.height <= 96) {
        POINTER_NEW_UPDATE nu{};
        nu.xorBpp = 32;
        POINTER_COLOR_UPDATE& c = nu.colorPtrAttr;
        c.cacheIndex = slot.index;
        c.hotSpotX = p.hot_x;
        c.hotSpotY = p.hot_y;
        c.width = p.width;
        c.height = p.height;
        c.lengthXorMask = static_cast<UINT16>(p.xor_mask.size());
        c.lengthAndMask = static_cast<UINT16>(p.and_mask.size());
        c.xorMaskData = p.xor_mask.data();
        c.andMaskData = p.and_mask.data();
        ok = up->PointerNew(ctx, &nu);
    } else {
        POINTER_LARGE_UPDATE lu{};
        lu.xorBpp = 32;
        lu.cacheIndex = slot.index;
        lu.hotSpotX = p.hot_x;
        lu.hotSpotY = p.hot_y;
        lu.width = p.width;
        lu.height = p.height;
        lu.lengthXorMask = static_cast<UINT32>(p.xor_mask.size());
        lu.lengthAndMask = static_cast<UINT32>(p.and_mask.size());
        lu.xorMaskData = p.xor_mask.data();
        lu.andMaskData = p.and_mask.data();
        ok = up->PointerLarge(ctx, &lu);
    }
    // A failed send leaves the client's slot unknown; forget it so the
    // shape is sent again next time.
    LOG_INFO("pointer %ux%u hotspot %u,%u -> slot %u%s", p.width, p.height, p.hot_x, p.hot_y,
             slot.index, ok ? "" : " FAILED");
    if (ok)
        shown_pointer_ = slot.index;
    else
        pointer_cache_ = std::make_unique<PointerCache>(pointer_cache_capacity_);
}

void Peer::on_key(uint16_t flags, uint8_t code)
{
    if (trace_latency())
        LOG_INFO("trace: key 0x%02x %s at %.3f ms", code, (flags & KBD_FLAGS_RELEASE) ? "up" : "down",
                 static_cast<double>(now_ns()) / 1e6);
    if (!mutter_)
        return;
    const int ev = keys_.decode(code, flags);
    if (ev <= 0 || ev >= static_cast<int>(sizeof(key_down_)))
        return;
    const bool down = !(flags & KBD_FLAGS_RELEASE);
    if (down == key_down_[ev])
        return;  // client autorepeat; the compositor repeats on its own
    key_down_[ev] = down;
    mutter_->key(ev, down);
}

void Peer::on_mouse(uint16_t flags, uint16_t x, uint16_t y)
{
    if (!mutter_)
        return;
    if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)) {
        int rotation = flags & WheelRotationMask;
        if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
            rotation -= 0x200;  // 9 bit two's complement
        const int axis = (flags & PTR_FLAGS_HWHEEL) ? 1 : 0;
        // RDP: positive is away from the user (up) or right; the compositor
        // wants positive for down or right.
        wheel_acc_[axis] += axis == 0 ? -rotation : rotation;
        const int steps = wheel_acc_[axis] / 120;
        if (steps != 0) {
            wheel_acc_[axis] -= steps * 120;
            mutter_->axis_discrete(axis, steps);
        }
        return;
    }
    if (flags & PTR_FLAGS_MOVE) {
        // a jump across a quarter of the desktop or more (a probe's, not a hand's)
        if (trace_latency() && std::abs(static_cast<int>(x) - static_cast<int>(last_x_)) * 4 >= layout_.width)
            LOG_INFO("trace: pointer jump to %u at %.3f ms", x, static_cast<double>(now_ns()) / 1e6);
        last_x_ = x;
        mutter_->motion_absolute(x, y);
    }
    static const struct
    {
        uint16_t flag;
        int button;
    } kButtons[] = {
        {PTR_FLAGS_BUTTON1, BTN_LEFT}, {PTR_FLAGS_BUTTON2, BTN_RIGHT}, {PTR_FLAGS_BUTTON3, BTN_MIDDLE}};
    for (const auto& b : kButtons) {
        if (!(flags & b.flag))
            continue;
        const bool down = (flags & PTR_FLAGS_DOWN) != 0;
        if (down == ((buttons_down_ & b.flag) != 0))
            continue;
        buttons_down_ = down ? (buttons_down_ | b.flag) : (buttons_down_ & ~b.flag);
        if (!(flags & PTR_FLAGS_MOVE))
            mutter_->motion_absolute(x, y);
        mutter_->button(b.button, down);
    }
}

void Peer::on_extended_mouse(uint16_t flags, uint16_t x, uint16_t y)
{
    if (!mutter_)
        return;
    mutter_->motion_absolute(x, y);
    const bool down = (flags & PTR_XFLAGS_DOWN) != 0;
    if (flags & PTR_XFLAGS_BUTTON1)
        mutter_->button(BTN_SIDE, down);
    if (flags & PTR_XFLAGS_BUTTON2)
        mutter_->button(BTN_EXTRA, down);
}

void Peer::release_all()
{
    if (!mutter_)
        return;
    for (int i = 0; i < static_cast<int>(sizeof(key_down_)); i++) {
        if (key_down_[i]) {
            key_down_[i] = false;
            mutter_->key(i, false);
        }
    }
    if (buttons_down_ & PTR_FLAGS_BUTTON1)
        mutter_->button(BTN_LEFT, false);
    if (buttons_down_ & PTR_FLAGS_BUTTON2)
        mutter_->button(BTN_RIGHT, false);
    if (buttons_down_ & PTR_FLAGS_BUTTON3)
        mutter_->button(BTN_MIDDLE, false);
    buttons_down_ = 0;
}

}  // namespace urdp

namespace urdp {

namespace {

// PCM 16-bit stereo: what the sink gives, and what every client takes
AUDIO_FORMAT pcm_format(uint32_t rate)
{
    AUDIO_FORMAT f{};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = rate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = rate * 4;
    return f;
}

// FreeRDP frees data (malloc'd) with the list
AUDIO_FORMAT to_audio_format(const WaveFormat& w)
{
    AUDIO_FORMAT f{};
    f.wFormatTag = w.tag;
    f.nChannels = w.channels;
    f.nSamplesPerSec = w.rate;
    f.nAvgBytesPerSec = w.avg_bytes_per_sec;
    f.nBlockAlign = w.block_align;
    f.wBitsPerSample = w.bits;
    f.cbSize = static_cast<UINT16>(w.extra.size());
    if (!w.extra.empty()) {
        f.data = static_cast<BYTE*>(malloc(w.extra.size()));
        if (f.data)
            std::memcpy(f.data, w.extra.data(), w.extra.size());
        else
            f.cbSize = 0;
    }
    return f;
}

WaveFormat to_wave_format(const AUDIO_FORMAT& f)
{
    WaveFormat w;
    w.tag = f.wFormatTag;
    w.channels = f.nChannels;
    w.rate = f.nSamplesPerSec;
    w.avg_bytes_per_sec = f.nAvgBytesPerSec;
    w.block_align = f.nBlockAlign;
    w.bits = f.wBitsPerSample;
    if (f.data && f.cbSize)
        w.extra.assign(f.data, f.data + f.cbSize);
    return w;
}

constexpr AudioCodec kCodecs[] = {AudioCodec::Pcm,     AudioCodec::Alaw, AudioCodec::Mulaw,
                                  AudioCodec::ImaAdpcm, AudioCodec::MsAdpcm, AudioCodec::Aac,
                                  AudioCodec::Mp3,     AudioCodec::Opus};

std::string describe(const AUDIO_FORMAT& f)
{
    char b[96];
    std::snprintf(b, sizeof b, "0x%04x %u Hz %u ch %u bit %u B/s align %u extra %u", f.wFormatTag, f.nSamplesPerSec,
                  f.nChannels, f.wBitsPerSample, f.nAvgBytesPerSec, f.nBlockAlign, f.cbSize);
    return b;
}

// [MS-RDPEA] 2.2.2.1 wVersion: Wave2 PDUs from version 8 (Windows 8) on
constexpr UINT16 kRdpsndVersionWin8 = 0x08;

AUDIO_FORMAT kSourceFormat = pcm_format(AudioSink::kRate);

}  // namespace

bool Peer::clip_post(ClipThread::Event e, size_t bytes)
{
    std::lock_guard lk(clip_mx_);
    return clip_ && clip_->post(std::move(e), bytes);
}

void Peer::open_vsync()
{
    vsync_tried_ = true;
    if (!WTSVirtualChannelManagerIsChannelJoined(vcm_, kVsyncChannelName))
        return;  // a standard client
    vsync_ch_ = WTSVirtualChannelOpen(vcm_, WTS_CURRENT_SESSION, const_cast<char*>(kVsyncChannelName));
    if (!vsync_ch_) {
        LOG_WARN("cannot open the %s channel", kVsyncChannelName);
        return;
    }
    void* buf = nullptr;
    DWORD len = 0;
    if (WTSVirtualChannelQuery(vsync_ch_, WTSVirtualEventHandle, &buf, &len) && buf && len == sizeof(HANDLE))
        vsync_event_ = *static_cast<HANDLE*>(buf);
    WTSFreeMemory(buf);
    auto hello = vsync_message(0);
    ULONG written = 0;
    if (!vsync_event_ ||
        !WTSVirtualChannelWrite(vsync_ch_, reinterpret_cast<PCHAR>(hello.data()), static_cast<ULONG>(hello.size()), &written)) {
        LOG_WARN("the %s channel does not work: frames go on the server's clock", kVsyncChannelName);
        close_vsync();
        return;
    }
    LOG_INFO("the client tells its refreshes: frames go in step with them");
}

void Peer::read_vsync()
{
    uint8_t buf[64];
    ULONG n = 0;
    while (vsync_ch_ && WTSVirtualChannelRead(vsync_ch_, 0, reinterpret_cast<PCHAR>(buf), sizeof buf, &n) && n) {
        if (const std::optional<int32_t> s = parse_vsync_message(buf, n); s && pipeline_)
            pipeline_->shift_phase(static_cast<int64_t>(*s) * 1000);
        n = 0;
    }
}

void Peer::close_vsync()
{
    if (vsync_ch_)
        WTSVirtualChannelClose(vsync_ch_);
    vsync_ch_ = nullptr;
    vsync_event_ = nullptr;
}

void Peer::open_clipboard()
{
    clip_tried_ = true;
    const ServerConfig& cfg = server_->config();
    if (!cfg.clipboard)
        return;
    if (!WTSVirtualChannelManagerIsChannelJoined(vcm_, "cliprdr")) {
        LOG_INFO("clipboard: the client has no clipboard channel");
        return;
    }
    auto ch = ClipChannel::create(vcm_, client_->context,
                                  [this](ClipThread::Event e, size_t bytes) { return clip_post(std::move(e), bytes); });
    if (!ch)
        return;
    ClipBridge::Config bc;
    bc.cache_dir = cfg.clip_cache_dir;
    bc.log = [](const std::string& m) { LOG_INFO("%s", m.c_str()); };
    if (const char* t = getenv("URDP_CLIP_TRACE"); t && *t == '1')
        bc.trace = [](const std::string& m) { LOG_INFO("%s", m.c_str()); };
    {
        std::lock_guard lk(clip_mx_);
        clip_ = std::make_unique<ClipThread>(mutter_.get(), ch.get(), bc);
    }
    clip_channel_ = std::move(ch);
    if (!clip_channel_->start() || !mutter_->enable_clipboard()) {
        LOG_WARN("clipboard: off for this connection");
        close_clipboard();
        return;
    }
    LOG_INFO("clipboard open%s", cfg.clip_cache_dir.empty() ? " (no files from the client: no cache directory)" : "");
}

void Peer::close_clipboard()
{
    // no more events; the bridge's thread ends (it still calls on the
    // channel and the desktop), then the channel's
    std::unique_ptr<ClipThread> t;
    {
        std::lock_guard lk(clip_mx_);
        t = std::move(clip_);
    }
    t.reset();
    clip_channel_.reset();
}

void Peer::open_audio()
{
    snd_tried_ = true;
    AudioSink* sink = server_->audio();
    if (!sink)
        return;
    if (!WTSVirtualChannelManagerIsChannelJoined(vcm_, "rdpsnd")) {
        LOG_INFO("sound: the client has no sound channel (it plays sound itself, or none)");
        return;
    }
    snd_ = rdpsnd_server_context_new(vcm_);
    if (!snd_)
        return;
    snd_->data = this;
    snd_->rdpcontext = client_->context;
    // the context frees the list (free()), so it comes from FreeRDP. PCM at
    // 48 kHz (the sink's rate) and 44.1 kHz (converted by FreeRDP), and the
    // formats we encode ourselves, at 48 kHz.
    const uint32_t block_frames = AudioSink::kRate * server_->config().audio_block_ms / 1000;
    const size_t n = 1 + std::size(kCodecs);
    snd_->server_formats = audio_formats_new(n);
    if (!snd_->server_formats) {
        rdpsnd_server_context_free(snd_);
        snd_ = nullptr;
        return;
    }
    size_t k = 0;
    const auto& cfg = server_->config();
    for (AudioCodec c : kCodecs)
        snd_->server_formats[k++] = to_audio_format(audio_wave_format(
            c, AudioSink::kRate, AudioSink::kChannels, block_frames, c == cfg.audio_codec ? cfg.audio_bitrate : 0));
    snd_->server_formats[k++] = pcm_format(44100);
    snd_->num_server_formats = static_cast<UINT16>(k);
    snd_->src_format = &kSourceFormat;
    snd_->latency = server_->config().audio_block_ms;
    snd_->Activated = [](RdpsndServerContext* c) { static_cast<Peer*>(c->data)->on_audio_activated(); };
    snd_->ConfirmBlock = [](RdpsndServerContext* c, BYTE block, UINT16) -> UINT {
        Peer* p = static_cast<Peer*>(c->data);
        const uint64_t at = p->snd_sent_at_[block];
        if (at) {
            const uint64_t ms = GetTickCount64() - at;
            p->snd_confirmed_++;
            p->snd_confirm_ms_sum_ += ms;
            p->snd_confirm_ms_max_ = std::max(p->snd_confirm_ms_max_, ms);
            p->snd_sent_at_[block] = 0;
        }
        return CHANNEL_RC_OK;
    };
    if (snd_->Initialize(snd_, FALSE) != CHANNEL_RC_OK) {
        LOG_WARN("sound: cannot open the channel");
        rdpsnd_server_context_free(snd_);
        snd_ = nullptr;
    }
}

void Peer::on_audio_activated()
{
    // the client's formats: our own blocks at the sink's rate, in Wave2
    // with their timestamps (clients of Windows 8 and later), in the codec
    // wished for if the client takes it, else in one it takes
    // (choose_audio_format()); without Wave2 PCM 44.1 kHz, converted by
    // FreeRDP
    const bool wave2 = snd_->clientVersion >= kRdpsndVersionWin8;
    // the server's --audio-codec is a preference: any format the client
    // takes and the server encodes does
    const AudioCodec want = server_->config().audio_codec;
    // what clients take differs (and is not documented): logged once each
    std::string list;
    std::vector<WaveFormat> formats;
    for (UINT16 i = 0; i < snd_->num_client_formats; i++) {
        list += (i ? "; " : "") + describe(snd_->client_formats[i]);
        formats.push_back(to_wave_format(snd_->client_formats[i]));
    }
    LOG_INFO("sound: the client takes %u format(s): %s", snd_->num_client_formats, list.c_str());
    const AudioChoice choice =
        choose_audio_format(formats, wave2, want, AudioSink::kRate, AudioSink::kChannels);
    int pick = choice.pick;
    if (pick >= 0) {
        const AudioCodec got = audio_codec_of(formats[pick]).value_or(AudioCodec::Pcm);
        const auto name = [](AudioCodec c) { return c == AudioCodec::Pcm ? "PCM" : audio_codec_name(c); };
        if (got != want)
            LOG_INFO("sound: the client does not take %s%s, sending %s", name(want),
                     want != AudioCodec::Pcm && !wave2 ? " (needs Wave2, client version 8)" : "", name(got));
    }
    // a library that refuses the parameters: PCM after all
    std::unique_ptr<AudioEncoder> encoder;
    const uint32_t block_ms = std::clamp<uint32_t>(server_->config().audio_block_ms, 5, 100);
    bool coded = choice.coded;
    if (coded) {
        encoder = std::make_unique<AudioEncoder>(formats[pick], AudioSink::kRate * block_ms / 1000);
        if (!encoder->ok()) {
            LOG_WARN("sound: the %s encoder refused %s, sending PCM",
                     audio_codec_name(audio_codec_of(formats[pick]).value_or(AudioCodec::Pcm)),
                     describe(snd_->client_formats[pick]).c_str());
            encoder.reset();
            coded = false;
            pick = choice.pcm;
        }
    }
    if (pick < 0) {
        LOG_WARN("sound: the client takes no format the server encodes (%u formats), no sound",
                 snd_->num_client_formats);
        return;
    }
    snd_wave2_ = (coded || formats[pick].rate == AudioSink::kRate) && wave2;
    // Wave2 blocks carry their format number and are encoded here; FreeRDP
    // only needs the selection for its own conversion (Wave), and it may not
    // know the codec (its encoders are build options)
    if (snd_->SelectFormat(snd_, static_cast<UINT16>(pick)) != CHANNEL_RC_OK && !snd_wave2_) {
        LOG_WARN("sound: cannot select the format");
        return;
    }
    snd_format_ = static_cast<uint16_t>(pick);
    const WaveFormat chosen = to_wave_format(snd_->client_formats[pick]);
    audio_block_frames_ = AudioSink::kRate * block_ms / 1000;
    audio_encoder_.reset();
    audio_delay_ns_ = 0;
    if (snd_wave2_) {
        audio_encoder_ = encoder ? std::move(encoder) : std::make_unique<AudioEncoder>(chosen);
        // ADPCM, AAC, MP3, Opus: whole blocks / packets of the format
        if (audio_encoder_->samples_per_block() > 1)
            audio_block_frames_ = audio_encoder_->samples_per_block();
        // the sound of a packet comes out of the decoder this much earlier
        // than its block went in: stamped with that time
        audio_delay_ns_ = uint64_t{audio_encoder_->delay_frames()} * 1'000'000'000 / AudioSink::kRate;
    }
    // at most half a second waits; older sound is dropped
    audio_ring_ = std::make_unique<AudioRing>(AudioSink::kRate, AudioSink::kChannels, AudioSink::kRate / 2);
    AudioRing* ring = audio_ring_.get();
    HANDLE ev = audio_event_;
    snd_consumer_ = server_->audio()->set_consumer([ring, ev](const int16_t* s, uint32_t frames, uint64_t ns) {
        ring->push(s, frames, ns);
        (void)SetEvent(ev);
    });
    snd_playing_ = true;
    LOG_INFO("sound: %u Hz %s (%u kbit/s), %s, blocks of %u frames, codec delay %.1f ms, client version %u",
             chosen.rate, audio_codec_name(audio_codec_of(chosen).value_or(AudioCodec::Pcm)),
             chosen.avg_bytes_per_sec * 8 / 1000, snd_wave2_ ? "Wave2 with timestamps" : "Wave", audio_block_frames_,
             audio_delay_ns_ / 1e6, snd_->clientVersion);
}

void Peer::send_audio()
{
    if (!snd_playing_ || !audio_ring_)
        return;
    uint64_t first_ns = 0;
    while (audio_ring_->pop(audio_block_frames_, &audio_block_, &first_ns)) {
        const uint32_t day_ms = ms_of_day(first_ns - std::min(first_ns, audio_delay_ns_));
        const UINT16 ts = static_cast<UINT16>(day_ms & 0xFFFF);
        const BYTE block = snd_->block_no;
        UINT rc = CHANNEL_RC_OK;
        if (snd_wave2_ && audio_encoder_) {
            audio_encoded_.clear();
            if (!audio_encoder_->encode(audio_block_.data(), audio_block_frames_, &audio_encoded_)) {
                LOG_WARN("sound: the %s encoder failed, no more sound", audio_codec_name(audio_encoder_->codec()));
                close_audio();
                return;
            }
            if (audio_encoded_.empty())
                continue;  // the encoder is filling its look-ahead
            snd_encoded_bytes_ += audio_encoded_.size();
            rc = snd_->SendSamples2(snd_, snd_format_, audio_encoded_.data(), audio_encoded_.size(), ts, day_ms);
        } else
            rc = snd_->SendSamples(snd_, audio_block_.data(), audio_block_frames_, ts);
        if (rc != CHANNEL_RC_OK) {
            LOG_WARN("sound: sending failed (0x%08x), no more sound", rc);
            close_audio();
            return;
        }
        if (snd_->block_no != block) {  // a PDU left (Wave buffers several blocks)
            snd_sent_at_[block] = GetTickCount64();
            snd_blocks_++;
        }
    }
}

void Peer::close_audio()
{
    if (snd_consumer_ && server_->audio())
        server_->audio()->clear_consumer(snd_consumer_);
    snd_consumer_ = 0;
    snd_playing_ = false;
    if (audio_ring_) {
        LOG_INFO("sound: %llu blocks sent, %llu confirmed, confirmation after %.1f ms on average, at most %llu ms; "
                 "%llu frames dropped (the connection fell behind); %llu kB encoded",
                 static_cast<unsigned long long>(snd_blocks_), static_cast<unsigned long long>(snd_confirmed_),
                 snd_confirmed_ ? static_cast<double>(snd_confirm_ms_sum_) / static_cast<double>(snd_confirmed_) : 0.0,
                 static_cast<unsigned long long>(snd_confirm_ms_max_),
                 static_cast<unsigned long long>(audio_ring_->dropped_frames()),
                 static_cast<unsigned long long>(snd_encoded_bytes_ / 1000));
        audio_ring_.reset();
    }
    if (snd_) {
        if (snd_->Stop)
            (void)snd_->Stop(snd_);
        rdpsnd_server_context_free(snd_);
        snd_ = nullptr;
    }
}

}  // namespace urdp
