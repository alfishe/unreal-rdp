// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/server.h"

#include <chrono>

#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>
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

Server::~Server() { (void)CloseHandle(stop_event_); }

void Server::stop() { (void)SetEvent(stop_event_); }

void Server::set_active(Peer* peer)
{
    std::unique_lock lk(mx_);
    if (active_ && active_ != peer) {
        active_->request_disconnect();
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
    std::unique_lock lk(mx_);
    desktop_ready_ = false;
    if (active_) {
        active_->request_disconnect(error_info);
        if (!active_cleared_.wait_for(lk, std::chrono::seconds(10), [&] { return active_ == nullptr; }))
            LOG_WARN("the connection is still shutting down, ending the desktop anyway");
    }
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
        std::lock_guard lk(mx_);
        if (active_)
            active_->request_disconnect();
    }
    l->Close(l);
    freerdp_listener_free(l);
    WSACleanup();
    return rc;
}

}  // namespace urdp
