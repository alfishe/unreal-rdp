// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/mutter_session.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>

#include "util/log.h"

namespace urdp {
namespace {

constexpr const char* kRdName = "org.gnome.Mutter.RemoteDesktop";
constexpr const char* kRdPath = "/org/gnome/Mutter/RemoteDesktop";
constexpr const char* kRdSessionIface = "org.gnome.Mutter.RemoteDesktop.Session";
constexpr const char* kScName = "org.gnome.Mutter.ScreenCast";
constexpr const char* kScPath = "/org/gnome/Mutter/ScreenCast";
constexpr const char* kScSessionIface = "org.gnome.Mutter.ScreenCast.Session";
constexpr const char* kScStreamIface = "org.gnome.Mutter.ScreenCast.Stream";

GVariant* call(GDBusConnection* bus, const char* dest, const char* path, const char* iface,
               const char* method, GVariant* args, const char* ret)
{
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus, dest, path, iface, method, args,
                                              ret ? G_VARIANT_TYPE(ret) : nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &err);
    if (!r) {
        LOG_ERR("%s.%s: %s", iface, method, err->message);
        g_error_free(err);
    }
    return r;
}

// No progress on a clipboard pipe for this long: given up
constexpr int kPipeStallMs = 10'000;

// "mime-types": mutter 46 sends "(as)"; "as" taken too
std::vector<std::string> mime_types_of(GVariant* dict)
{
    std::vector<std::string> out;
    GVariant* v = g_variant_lookup_value(dict, "mime-types", nullptr);
    if (v && g_variant_is_of_type(v, G_VARIANT_TYPE("(as)"))) {
        GVariant* inner = g_variant_get_child_value(v, 0);
        g_variant_unref(v);
        v = inner;
    }
    if (v && !g_variant_is_of_type(v, G_VARIANT_TYPE("as"))) {
        g_variant_unref(v);
        v = nullptr;
    }
    if (!v)
        return out;
    const gsize n = g_variant_n_children(v);
    for (gsize i = 0; i < n && i < 256; i++) {
        const char* m = nullptr;
        g_variant_get_child(v, i, "&s", &m);
        if (m)
            out.emplace_back(m);
    }
    g_variant_unref(v);
    return out;
}

// The fd of an "(h)" reply with its fd list, or -1
int take_fd(GVariant* r, GUnixFDList* fds)
{
    int fd = -1;
    if (r && fds) {
        gint32 idx = -1;
        g_variant_get(r, "(h)", &idx);
        GError* err = nullptr;
        fd = g_unix_fd_list_get(fds, idx, &err);
        if (fd < 0 && err) {
            LOG_WARN("clipboard: %s", err->message);
            g_error_free(err);
        }
    }
    if (r)
        g_variant_unref(r);
    if (fds)
        g_object_unref(fds);
    // never blocked in read() or write(): poll() waits, with a limit
    if (fd >= 0)
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

std::string take_object_path(GVariant* r)
{
    const char* p = nullptr;
    g_variant_get(r, "(&o)", &p);
    std::string s = p;
    g_variant_unref(r);
    return s;
}

}  // namespace

MutterSession::~MutterSession() { stop(); }

std::string MutterSession::primary_connector(const std::string& bus_address)
{
    GError* err = nullptr;
    GDBusConnection* bus =
        bus_address.empty()
            ? g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err)
            : g_dbus_connection_new_for_address_sync(
                  bus_address.c_str(),
                  static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                    G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                  nullptr, nullptr, &err);
    if (!bus) {
        LOG_ERR("D-Bus connect: %s", err ? err->message : "?");
        if (err)
            g_error_free(err);
        return {};
    }
    std::string result;
    GVariant* r = call(bus, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
                       "org.gnome.Mutter.DisplayConfig", "GetCurrentState", nullptr, nullptr);
    if (r) {
        // (serial, monitors, logical_monitors, properties); a logical monitor
        // is (x, y, scale, transform, primary, [(connector, vendor, product,
        // serial)], properties)
        GVariant* logical = g_variant_get_child_value(r, 2);
        const gsize n = g_variant_n_children(logical);
        for (gsize i = 0; i < n && result.empty(); i++) {
            GVariant* lm = g_variant_get_child_value(logical, i);
            gboolean primary = FALSE;
            g_variant_get_child(lm, 4, "b", &primary);
            GVariant* mons = g_variant_get_child_value(lm, 5);
            if ((primary || i + 1 == n) && g_variant_n_children(mons) > 0) {
                const char* connector = nullptr;
                g_variant_get_child(mons, 0, "(&s&s&s&s)", &connector, nullptr, nullptr, nullptr);
                if (connector)
                    result = connector;
            }
            g_variant_unref(mons);
            g_variant_unref(lm);
        }
        g_variant_unref(logical);
        g_variant_unref(r);
    }
    g_object_unref(bus);
    return result;
}

bool MutterSession::start(const Config& cfg, std::function<void()> on_closed)
{
    on_closed_ = std::move(on_closed);
    cfg_ = cfg;
    ctx_ = g_main_context_new();
    g_main_context_push_thread_default(ctx_);
    bool ok = false;
    do {
        GError* err = nullptr;
        if (cfg.bus_address.empty()) {
            bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        } else {
            bus_ = g_dbus_connection_new_for_address_sync(
                cfg.bus_address.c_str(),
                static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                  G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr, nullptr, &err);
        }
        if (!bus_) {
            LOG_ERR("D-Bus connect: %s", err ? err->message : "?");
            if (err)
                g_error_free(err);
            break;
        }

        GVariant* r = call(bus_, kRdName, kRdPath, kRdName, "CreateSession", nullptr, "(o)");
        if (!r)
            break;
        rd_path_ = take_object_path(r);
        g_dbus_connection_signal_subscribe(
            bus_, nullptr, kRdSessionIface, "Closed", rd_path_.c_str(), nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*,
               gpointer user) {
                auto* self = static_cast<MutterSession*>(user);
                if (self->stopping_)
                    return;
                LOG_WARN("compositor closed the remote desktop session");
                self->closed_ = true;
                std::function<void()> f;
                {
                    std::lock_guard lk(self->handlers_mx_);
                    f = self->on_closed_;
                }
                if (f)
                    f();
            },
            this, nullptr);

        if (cfg_.on_selection_owner && cfg_.on_selection_transfer) {
            g_dbus_connection_signal_subscribe(
                bus_, nullptr, kRdSessionIface, "SelectionOwnerChanged", rd_path_.c_str(), nullptr,
                G_DBUS_SIGNAL_FLAGS_NONE,
                [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* params,
                   gpointer user) {
                    auto* self = static_cast<MutterSession*>(user);
                    if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(a{sv})")))
                        return;
                    GVariant* dict = g_variant_get_child_value(params, 0);
                    gboolean ours = FALSE;
                    g_variant_lookup(dict, "session-is-owner", "b", &ours);
                    const auto mimes = mime_types_of(dict);
                    g_variant_unref(dict);
                    std::function<void(const std::vector<std::string>&, bool)> f;
                    {
                        // the owner also between connections: the next
                        // one's clipboard starts from it
                        std::lock_guard lk(self->handlers_mx_);
                        self->owner_mimes_ = mimes;
                        self->owner_ours_ = ours;
                        self->owner_known_ = true;
                        if (self->clipboard_)
                            f = self->cfg_.on_selection_owner;
                    }
                    if (f)
                        f(mimes, ours);
                },
                this, nullptr);
            g_dbus_connection_signal_subscribe(
                bus_, nullptr, kRdSessionIface, "SelectionTransfer", rd_path_.c_str(), nullptr,
                G_DBUS_SIGNAL_FLAGS_NONE,
                [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* params,
                   gpointer user) {
                    auto* self = static_cast<MutterSession*>(user);
                    if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(su)")))
                        return;
                    const char* mime = nullptr;
                    guint32 serial = 0;
                    g_variant_get(params, "(&su)", &mime, &serial);
                    std::function<void(const std::string&, uint32_t)> f;
                    {
                        std::lock_guard lk(self->handlers_mx_);
                        if (self->clipboard_)
                            f = self->cfg_.on_selection_transfer;
                    }
                    if (f)
                        f(mime ? mime : "", serial);
                    else
                        self->refuse(serial);  // no client: a paste gets nothing at once, not after a timeout
                },
                this, nullptr);
        }

        r = call(bus_, kRdName, rd_path_.c_str(), "org.freedesktop.DBus.Properties", "Get",
                 g_variant_new("(ss)", kRdSessionIface, "SessionId"), "(v)");
        if (!r)
            break;
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        std::string session_id = g_variant_get_string(v, nullptr);
        g_variant_unref(v);
        g_variant_unref(r);

        GVariantBuilder props;
        g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&props, "{sv}", "remote-desktop-session-id",
                              g_variant_new_string(session_id.c_str()));
        r = call(bus_, kScName, kScPath, kScName, "CreateSession", g_variant_new("(a{sv})", &props),
                 "(o)");
        if (!r)
            break;
        sc_path_ = take_object_path(r);

        g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&props, "{sv}", "cursor-mode",
                              g_variant_new_uint32(static_cast<uint32_t>(cfg.cursor)));
        if (cfg.kind == StreamKind::VirtualMonitor) {
            g_variant_builder_add(&props, "{sv}", "is-platform", g_variant_new_boolean(TRUE));
            r = call(bus_, kScName, sc_path_.c_str(), kScSessionIface, "RecordVirtual",
                     g_variant_new("(a{sv})", &props), "(o)");
        } else {
            r = call(bus_, kScName, sc_path_.c_str(), kScSessionIface, "RecordMonitor",
                     g_variant_new("(sa{sv})", cfg.connector.c_str(), &props), "(o)");
        }
        if (!r)
            break;
        stream_path_ = take_object_path(r);
        g_dbus_connection_signal_subscribe(
            bus_, nullptr, kScStreamIface, "PipeWireStreamAdded", stream_path_.c_str(), nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const char*, const char*, const char*, const char*,
               GVariant* params, gpointer user) {
                uint32_t node = 0;
                g_variant_get(params, "(u)", &node);
                static_cast<MutterSession*>(user)->node_id_ = node;
            },
            this, nullptr);

        r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "Start", nullptr, nullptr);
        if (!r)
            break;
        g_variant_unref(r);
        started_ = true;

        const uint64_t deadline = now_ns() + 10'000'000'000ULL;
        while (node_id_ == 0 && now_ns() < deadline)
            g_main_context_iteration(ctx_, TRUE);
        if (node_id_ == 0) {
            LOG_ERR("no PipeWire stream from the compositor");
            break;
        }
        ok = true;
    } while (false);
    g_main_context_pop_thread_default(ctx_);
    if (!ok)
        return false;

    LOG_INFO("remote desktop session %s, PipeWire node %u", rd_path_.c_str(), node_id_.load());
    loop_ = g_main_loop_new(ctx_, FALSE);
    loop_thread_ = std::thread([this] {
        g_main_context_push_thread_default(ctx_);
        g_main_loop_run(loop_);
        g_main_context_pop_thread_default(ctx_);
    });
    return true;
}

void MutterSession::release()
{
    // The clipboard stays on in the compositor: mutter 46 never enables it
    // again once disabled ("Already enabled": DisableClipboard leaves its
    // flag set but drops the owner-changed handler). Our side goes off:
    // pastes from the session are refused until the next connection.
    {
        std::lock_guard lk(handlers_mx_);
        clipboard_ = false;
    }
    rebind(nullptr, nullptr, nullptr);
    // the client's clipboard goes with it (as DisableClipboard did)
    if (bus_ && started_ && rd_clipboard_on_)
        unset_selection();
}

void MutterSession::unset_selection()
{
    // SetSelection without mime-types gives our offer up (if the desktop
    // holds one). Not Disable + EnableClipboard: mutter 46 refuses the
    // second ("Already enabled") and drops its owner-changed handler: the
    // clipboard was dead for the rest of the connection.
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    GVariant* r =
        call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SetSelection", g_variant_new("(a{sv})", &opts), nullptr);
    if (r)
        g_variant_unref(r);
}

void MutterSession::refuse(uint32_t serial)
{
    GError* err = nullptr;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SelectionWrite", g_variant_new("(u)", serial),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &fds, nullptr, &err);
    if (!r) {
        if (err)
            g_error_free(err);
        if (fds)
            g_object_unref(fds);
        return;
    }
    const int fd = take_fd(r, fds);
    if (fd >= 0)
        close(fd);
    r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SelectionWriteDone",
             g_variant_new("(ub)", serial, FALSE), nullptr);
    if (r)
        g_variant_unref(r);
}

void MutterSession::rebind(std::function<void(const std::vector<std::string>& mimes, bool ours)> on_selection_owner,
                           std::function<void(const std::string& mime, uint32_t serial)> on_selection_transfer,
                           std::function<void()> on_closed)
{
    std::lock_guard lk(handlers_mx_);
    cfg_.on_selection_owner = std::move(on_selection_owner);
    cfg_.on_selection_transfer = std::move(on_selection_transfer);
    on_closed_ = std::move(on_closed);
}

void MutterSession::stop()
{
    stopping_ = true;
    if (bus_ && started_ && clipboard_.exchange(false)) {
        GVariant* r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "DisableClipboard", nullptr, nullptr);
        if (r)
            g_variant_unref(r);
    }
    if (bus_ && started_ && !rd_path_.empty()) {
        GVariant* r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "Stop", nullptr,
                           nullptr);
        if (r)
            g_variant_unref(r);
    }
    started_ = false;
    if (loop_) {
        g_main_loop_quit(loop_);
        if (loop_thread_.joinable())
            loop_thread_.join();
        g_main_loop_unref(loop_);
        loop_ = nullptr;
    }
    if (bus_) {
        g_dbus_connection_flush_sync(bus_, nullptr, nullptr);
        g_object_unref(bus_);
        bus_ = nullptr;
    }
    if (ctx_) {
        g_main_context_unref(ctx_);
        ctx_ = nullptr;
    }
}

void MutterSession::notify(const char* method, GVariant* args)
{
    if (!bus_ || !started_) {
        g_variant_unref(g_variant_ref_sink(args));
        return;
    }
    g_dbus_connection_call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, method, args, nullptr,
                           G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
}

void MutterSession::key(int evdev_code, bool down)
{
    notify("NotifyKeyboardKeycode",
           g_variant_new("(ub)", static_cast<uint32_t>(evdev_code), down ? TRUE : FALSE));
}

void MutterSession::button(int evdev_button, bool down)
{
    notify("NotifyPointerButton", g_variant_new("(ib)", evdev_button, down ? TRUE : FALSE));
}

void MutterSession::motion_absolute(double x, double y)
{
    notify("NotifyPointerMotionAbsolute", g_variant_new("(sdd)", stream_path_.c_str(), x, y));
}

void MutterSession::axis_discrete(int axis, int steps)
{
    notify("NotifyPointerAxisDiscrete",
           g_variant_new("(ui)", static_cast<uint32_t>(axis), steps));
}

// --- the clipboard ---

bool MutterSession::enable_clipboard()
{
    {
        std::lock_guard lk(handlers_mx_);
        if (!bus_ || !started_ || !cfg_.on_selection_owner)
            return false;
    }
    if (rd_clipboard_on_) {
        // a kept session: on in the compositor since an earlier connection;
        // this one learns the desktop's current owner from what we saw
        std::function<void(const std::vector<std::string>&, bool)> f;
        std::vector<std::string> mimes;
        bool ours = false;
        {
            std::lock_guard lk(handlers_mx_);
            clipboard_ = true;
            if (owner_known_ && !owner_mimes_.empty()) {
                f = cfg_.on_selection_owner;
                mimes = owner_mimes_;
                ours = owner_ours_;
            }
        }
        if (f)
            f(mimes, ours);
        return true;
    }
    // before the call: the first SelectionOwnerChanged may come at once
    clipboard_ = true;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    GVariant* r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "EnableClipboard",
                       g_variant_new("(a{sv})", &opts), nullptr);
    if (!r) {
        clipboard_ = false;
        return false;
    }
    g_variant_unref(r);
    rd_clipboard_on_ = true;
    return true;
}

void MutterSession::offer(const std::vector<std::string>& mimes)
{
    if (!clipboard_)
        return;
    if (mimes.empty()) {
        unset_selection();
        return;
    }
    GVariantBuilder types;
    g_variant_builder_init(&types, G_VARIANT_TYPE("as"));
    for (const auto& m : mimes)
        g_variant_builder_add(&types, "s", m.c_str());
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "mime-types", g_variant_builder_end(&types));
    GVariant* r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SetSelection",
                       g_variant_new("(a{sv})", &opts), nullptr);
    if (r)
        g_variant_unref(r);
}

std::optional<Bytes> MutterSession::read(const std::string& mime, size_t max_bytes)
{
    if (!clipboard_)
        return std::nullopt;
    GError* err = nullptr;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SelectionRead", g_variant_new("(s)", mime.c_str()),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &fds, nullptr, &err);
    if (!r) {
        LOG_WARN("clipboard: SelectionRead %s: %s", mime.c_str(), err ? err->message : "?");
        if (err)
            g_error_free(err);
        if (fds)
            g_object_unref(fds);
        return std::nullopt;
    }
    const int fd = take_fd(r, fds);
    if (fd < 0)
        return std::nullopt;
    Bytes out;
    bool ok = false;
    uint8_t buf[65536];
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        const int pr = poll(&p, 1, kPipeStallMs);
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0) {
            LOG_WARN("clipboard: the desktop's %s does not come", mime.c_str());
            break;
        }
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n < 0)
            break;
        if (n == 0) {
            ok = true;
            break;
        }
        if (out.size() + static_cast<size_t>(n) > max_bytes) {
            LOG_WARN("clipboard: the desktop's %s is over %zu bytes", mime.c_str(), max_bytes);
            break;
        }
        out.insert(out.end(), buf, buf + n);
    }
    close(fd);
    if (!ok)
        return std::nullopt;
    return out;
}

int MutterSession::accept(uint32_t serial)
{
    if (!clipboard_)
        return -1;
    GError* err = nullptr;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SelectionWrite", g_variant_new("(u)", serial),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &fds, nullptr, &err);
    if (!r) {
        LOG_WARN("clipboard: SelectionWrite: %s", err ? err->message : "?");
        if (err)
            g_error_free(err);
        if (fds)
            g_object_unref(fds);
        return -1;
    }
    return take_fd(r, fds);
}

void MutterSession::complete(uint32_t serial, int handle, const std::optional<Bytes>& data)
{
    bool ok = false;
    if (handle >= 0) {
        ok = data.has_value();
        size_t done = 0;
        while (ok && data && done < data->size()) {
            pollfd p{handle, POLLOUT, 0};
            const int pr = poll(&p, 1, kPipeStallMs);
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr <= 0 || (p.revents & (POLLERR | POLLHUP))) {
                ok = false;  // nobody reads (SIGPIPE is ignored)
                break;
            }
            const ssize_t n = ::write(handle, data->data() + done, std::min<size_t>(data->size() - done, 65536));
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0) {
                ok = false;
                break;
            }
            done += static_cast<size_t>(n);
        }
        close(handle);
    }
    if (!clipboard_)
        return;
    GVariant* r = call(bus_, kRdName, rd_path_.c_str(), kRdSessionIface, "SelectionWriteDone",
                       g_variant_new("(ub)", serial, ok ? TRUE : FALSE), nullptr);
    if (r)
        g_variant_unref(r);
}

}  // namespace urdp
