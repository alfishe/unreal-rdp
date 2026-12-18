// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/server.h"

#include <chrono>

#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/error.h>
#include <freerdp/listener.h>
#include <winpr/ssl.h>
#include <winpr/synch.h>
#include <winpr/winsock.h>

#include "rdp/peer.h"
#include "util/log.h"

namespace urdp {

Server::Server(ServerConfig cfg) : cfg_(std::move(cfg))
{
    bus_address_ = cfg_.bus_address;
    stop_event_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
}

Server::~Server()
{
    drop_kept();
    (void)CloseHandle(stop_event_);
}

void Server::keep_session(std::unique_ptr<MutterSession> session, const std::string& bus, int width, int height,
                          int refresh_hz)
{
    if (!session)
        return;
    std::unique_ptr<MutterSession> old;
    {
        std::lock_guard lk(mx_);
        if (!ending_ && desktop_ready_ && bus == bus_address_ && !session->closed() && width > 0 && height > 0) {
            old = std::move(kept_);
            kept_ = std::move(session);
            kept_bus_ = bus;
            kept_width_ = width;
            kept_height_ = height;
            kept_hz_ = refresh_hz;
            LOG_INFO("virtual monitor %dx%d at %d Hz kept for the next connection", width, height, refresh_hz);
        } else {
            old = std::move(session);
        }
    }
    if (old)
        old->stop();
}

std::unique_ptr<MutterSession> Server::take_session(const std::string& bus, int width, int height, int refresh_hz)
{
    std::unique_ptr<MutterSession> s;
    bool match = false;
    {
        std::lock_guard lk(mx_);
        s = std::move(kept_);
        match = s && !s->closed() && bus == kept_bus_ && width == kept_width_ && height == kept_height_ &&
                refresh_hz == kept_hz_;
        if (s && !match)
            LOG_INFO("virtual monitor %dx%d at %d Hz not kept: the client asks for %dx%d at %d Hz%s", kept_width_,
                     kept_height_, kept_hz_, width, height, refresh_hz, s->closed() ? " (closed)" : "");
    }
    if (match)
        return s;
    if (s)
        s->stop();
    return nullptr;
}

void Server::drop_kept()
{
    std::unique_ptr<MutterSession> s;
    {
        std::lock_guard lk(mx_);
        s = std::move(kept_);
    }
    if (s)
        s->stop();
}

void Server::stop() { (void)SetEvent(stop_event_); }

void Server::set_active(Peer* peer)
{
    std::unique_lock lk(mx_);
    if (active_ && active_ != peer) {
        // with the reason: a client that connects again by itself after a
        // loss must not take the session back
        active_->request_disconnect(ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION);
        // Wait until the old connection has given back its compositor
        // session: until then its virtual monitor is still there, and the
        // new one would come up beside it instead of in its place.
        if (!active_cleared_.wait_for(lk, std::chrono::seconds(10), [&] { return active_ == nullptr; }))
            LOG_WARN("previous connection still shutting down, going ahead");
    }
    active_ = peer;
}

std::string Server::desktop_bus()
{
    std::unique_lock lk(mx_);
    if (!desktop_cv_.wait_for(lk, std::chrono::seconds(30), [&] { return desktop_ready_; }))
        return {};
    return bus_address_;
}

void Server::end_desktop(uint32_t error_info)
{
    {
        std::unique_lock lk(mx_);
        desktop_ready_ = false;
        if (active_) {
            active_->request_disconnect(error_info);
            if (!active_cleared_.wait_for(lk, std::chrono::seconds(10), [&] { return active_ == nullptr; }))
                LOG_WARN("the connection is still shutting down, ending the desktop anyway");
        }
    }
    drop_kept();  // its desktop goes
}

void Server::desktop_ready(const std::string& bus_address)
{
    {
        std::lock_guard lk(mx_);
        bus_address_ = bus_address;
        desktop_ready_ = true;
    }
    desktop_cv_.notify_all();
}

void Server::clear_active(Peer* peer)
{
    {
        std::lock_guard lk(mx_);
        if (active_ != peer)
            return;
        active_ = nullptr;
    }
    active_cleared_.notify_all();
}

int Server::run()
{
    if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
        return 1;
    if (!winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT))
        return 1;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;

    freerdp_listener* l = freerdp_listener_new();
    if (!l)
        return 1;
    l->info = this;
    l->PeerAccepted = [](freerdp_listener* listener, freerdp_peer* client) -> BOOL {
        auto* self = static_cast<Server*>(listener->info);
        return Peer::spawn(self, client) ? TRUE : FALSE;
    };
    const char* bind = cfg_.bind_address.empty() ? nullptr : cfg_.bind_address.c_str();
    if (!l->Open(l, bind, static_cast<UINT16>(cfg_.port))) {
        LOG_ERR("cannot listen on %s:%d", bind ? bind : "*", cfg_.port);
        freerdp_listener_free(l);
        return 1;
    }
    LOG_INFO("listening on %s:%d", bind ? bind : "*", cfg_.port);

    int rc = 0;
    while (true) {
        HANDLE handles[32];
        DWORD n = l->GetEventHandles(l, handles, 31);
        if (n == 0) {
            rc = 1;
            break;
        }
        handles[n++] = stop_event_;
        if (WaitForMultipleObjects(n, handles, FALSE, INFINITE) == WAIT_FAILED) {
            rc = 1;
            break;
        }
        if (WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0)
            break;
        if (!l->CheckFileDescriptor(l)) {
            LOG_ERR("listener failed");
            rc = 1;
            break;
        }
    }
    {
        std::unique_lock lk(mx_);
        ending_ = true;
        if (active_) {
            active_->request_disconnect();
            // its session is stopped, not kept (ending_), before the
            // desktop goes
            (void)active_cleared_.wait_for(lk, std::chrono::seconds(10), [&] { return active_ == nullptr; });
        }
    }
    drop_kept();
    l->Close(l);
    freerdp_listener_free(l);
    WSACleanup();
    return rc;
}

}  // namespace urdp
