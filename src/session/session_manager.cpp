// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/session_manager.h"

#include <gio/gio.h>

#include <cstdlib>

#include "util/log.h"

namespace urdp {

namespace {

constexpr const char* kName = "org.gnome.SessionManager";
constexpr const char* kPath = "/org/gnome/SessionManager";
constexpr const char* kPresencePath = "/org/gnome/SessionManager/Presence";
constexpr const char* kDialogIface = "org.gnome.SessionManager.EndSessionDialog";
constexpr const char* kDialogPath = "/org/gnome/SessionManager/EndSessionDialog";
constexpr const char* kShellName = "org.gnome.Shell";
constexpr const char* kShellPath = "/org/gnome/Shell";
constexpr const char* kPropsIface = "org.freedesktop.DBus.Properties";

// As gnome-shell knows them (its dbus-interfaces resources).
constexpr const char* kXml =
    "<node>"
    " <interface name='org.gnome.SessionManager'>"
    "  <method name='Logout'><arg type='u' direction='in'/></method>"
    "  <method name='Shutdown'/>"
    "  <method name='Reboot'/>"
    "  <method name='CanShutdown'><arg type='b' direction='out'/></method>"
    "  <method name='IsInhibited'><arg type='u' direction='in'/><arg type='b' direction='out'/></method>"
    "  <property name='SessionIsActive' type='b' access='read'/>"
    "  <signal name='InhibitorAdded'><arg type='o'/></signal>"
    "  <signal name='InhibitorRemoved'><arg type='o'/></signal>"
    " </interface>"
    " <interface name='org.gnome.SessionManager.Presence'>"
    "  <method name='SetStatus'><arg type='u' direction='in'/></method>"
    "  <property name='status' type='u' access='readwrite'/>"
    "  <signal name='StatusChanged'><arg type='u'/></signal>"
    " </interface>"
    "</node>";

GDBusNodeInfo* node_info()
{
    static GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kXml, nullptr);
    return info;
}

}  // namespace

struct SessionManagerCalls
{
    static void method(GDBusConnection*, const char*, const char*, const char* iface, const char* name,
                       GVariant* args, GDBusMethodInvocation* inv, gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        const std::string m = name;
        if (g_strcmp0(iface, "org.gnome.SessionManager.Presence") == 0) {
            if (m == "SetStatus") {
                guint32 status = 0;
                g_variant_get(args, "(u)", &status);
                set_status(self, status);
                g_dbus_method_invocation_return_value(inv, nullptr);
                return;
            }
        } else if (m == "Logout") {
            guint32 mode = 0;
            g_variant_get(args, "(u)", &mode);
            g_dbus_method_invocation_return_value(inv, nullptr);
            self->logout(mode);
            return;
        } else if (m == "CanShutdown") {
            g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
            return;
        } else if (m == "IsInhibited") {
            g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
            return;
        } else if (m == "Shutdown" || m == "Reboot") {
            g_dbus_method_invocation_return_dbus_error(inv, "org.gnome.SessionManager.NotSupported",
                                                       "the remote desktop cannot turn the machine off");
            return;
        }
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", name);
    }

    static GVariant* get(GDBusConnection*, const char*, const char*, const char*, const char* prop,
                         GError** err, gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        if (g_strcmp0(prop, "SessionIsActive") == 0)
            return g_variant_new_boolean(TRUE);
        if (g_strcmp0(prop, "status") == 0)
            return g_variant_new_uint32(self->presence_);
        g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
        return nullptr;
    }

    static gboolean set(GDBusConnection*, const char*, const char*, const char*, const char* prop,
                        GVariant* value, GError** err, gpointer user)
    {
        if (g_strcmp0(prop, "status") == 0) {
            set_status(static_cast<SessionManager*>(user), g_variant_get_uint32(value));
            return TRUE;
        }
        g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY, "%s is read only", prop);
        return FALSE;
    }

    static void set_status(SessionManager* self, guint32 status)
    {
        if (status == self->presence_)
            return;
        self->presence_ = status;
        g_dbus_connection_emit_signal(self->bus_, nullptr, kPresencePath, "org.gnome.SessionManager.Presence",
                                      "StatusChanged", g_variant_new("(u)", status), nullptr);
        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed, "{sv}", "status", g_variant_new_uint32(status));
        g_dbus_connection_emit_signal(self->bus_, nullptr, kPresencePath, "org.freedesktop.DBus.Properties",
                                      "PropertiesChanged",
                                      g_variant_new("(sa{sv}as)", "org.gnome.SessionManager.Presence",
                                                    &changed, nullptr),
                                      nullptr);
    }

    static void dialog_signal(GDBusConnection*, const char*, const char*, const char*, const char* signal,
                              GVariant*, gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        if (g_strcmp0(signal, "ConfirmedLogout") == 0) {
            LOG_INFO("log out confirmed");
            self->confirmed();
        } else if (g_strcmp0(signal, "Canceled") == 0) {
            LOG_INFO("log out canceled");
        }
    }

    static void opened(GObject* source, GAsyncResult* res, gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        GError* err = nullptr;
        GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
        if (r) {
            g_variant_unref(r);
            return;
        }
        // no dialog to ask with: the user did choose Log Out
        LOG_WARN("end session dialog: %s; logging out without asking", err ? err->message : "?");
        if (err)
            g_error_free(err);
        self->confirmed();
    }

    // Arms the startup overview watch, on the manager's thread.
    static gboolean arm_overview(gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        if (self->overview_timer_)
            return G_SOURCE_REMOVE;
        self->overview_until_ =
            g_get_monotonic_time() + int64_t(SessionManager::kStartupOverviewSeconds) * G_USEC_PER_SEC;
        self->overview_asking_ = false;
        self->overview_closed_ = false;
        self->overview_timer_ = g_timeout_source_new(200);
        g_source_set_callback(self->overview_timer_, overview_tick, self, nullptr);
        g_source_attach(self->overview_timer_, self->ctx_);
        return G_SOURCE_REMOVE;
    }

    // Every 200 ms in the startup window: is the overview open?
    static gboolean overview_tick(gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        if (g_get_monotonic_time() > self->overview_until_)
            return G_SOURCE_REMOVE;
        if (!self->overview_asking_) {
            self->overview_asking_ = true;
            g_dbus_connection_call(self->bus_, kShellName, kShellPath, kPropsIface, "Get",
                                   g_variant_new("(ss)", kShellName, "OverviewActive"), G_VARIANT_TYPE("(v)"),
                                   G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, overview_got, self);
        }
        return G_SOURCE_CONTINUE;
    }

    static void overview_got(GObject* source, GAsyncResult* res, gpointer user)
    {
        auto* self = static_cast<SessionManager*>(user);
        self->overview_asking_ = false;
        GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, nullptr);
        if (!r)
            return;  // no shell on the bus
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        const bool open = g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
        g_variant_unref(v);
        g_variant_unref(r);
        if (!open)
            return;
        // asked again while it hides (200 ms): said once
        if (!self->overview_closed_)
            LOG_INFO("closing the overview the shell opened at its start");
        self->overview_closed_ = true;
        g_dbus_connection_call(self->bus_, kShellName, kShellPath, kPropsIface, "Set",
                               g_variant_new("(ssv)", kShellName, "OverviewActive", g_variant_new_boolean(FALSE)),
                               nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr, nullptr);
    }
};

SessionManager::~SessionManager() { stop(); }

bool SessionManager::start(const std::string& bus_address, std::function<void()> on_logout)
{
    on_logout_ = std::move(on_logout);
    logged_out_ = false;
    ctx_ = g_main_context_new();
    g_main_context_push_thread_default(ctx_);
    GError* err = nullptr;
    bus_ = g_dbus_connection_new_for_address_sync(
        bus_address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &err);
    bool ok = bus_ != nullptr;
    if (!ok) {
        LOG_ERR("session manager: D-Bus connect: %s", err ? err->message : "?");
        if (err)
            g_error_free(err);
    }
    if (ok) {
        static const GDBusInterfaceVTable vtable{SessionManagerCalls::method, SessionManagerCalls::get,
                                                 SessionManagerCalls::set, {}};
        GDBusNodeInfo* info = node_info();
        objects_[0] = g_dbus_connection_register_object(bus_, kPath, info->interfaces[0], &vtable, this,
                                                        nullptr, nullptr);
        objects_[1] = g_dbus_connection_register_object(bus_, kPresencePath, info->interfaces[1], &vtable,
                                                        this, nullptr, nullptr);
        dialog_signal_ = g_dbus_connection_signal_subscribe(
            bus_, nullptr, kDialogIface, nullptr, kDialogPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            SessionManagerCalls::dialog_signal, this, nullptr);
        // RequestName directly: the reply says whether the name is ours
        GVariant* r = g_dbus_connection_call_sync(
            bus_, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", kName, 0x4u /* DO_NOT_QUEUE */), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
        guint32 reply = 0;
        if (r) {
            g_variant_get(r, "(u)", &reply);
            g_variant_unref(r);
        }
        ok = objects_[0] && objects_[1] && reply == 1 /* PRIMARY_OWNER */;
        if (!ok) {
            LOG_ERR("session manager: cannot take %s: %s", kName,
                    err ? err->message : "the name has another owner");
            if (err)
                g_error_free(err);
        }
    }
    g_main_context_pop_thread_default(ctx_);
    if (!ok) {
        stop();
        return false;
    }
    const char* keep = getenv("URDP_AB_STARTUP_OVERVIEW");
    keep_startup_overview_ = keep && *keep && *keep != '0';
    if (keep_startup_overview_)
        LOG_INFO("A/B: the shell's startup overview is left open (URDP_AB_STARTUP_OVERVIEW)");
    std::lock_guard lk(mx_);
    overview_armed_ = false;
    loop_ = g_main_loop_new(ctx_, FALSE);
    thread_ = std::thread([this] {
        g_main_context_push_thread_default(ctx_);
        g_main_loop_run(loop_);
        g_main_context_pop_thread_default(ctx_);
    });
    return true;
}

void SessionManager::first_monitor()
{
    std::lock_guard lk(mx_);
    if (!loop_ || overview_armed_ || keep_startup_overview_)
        return;
    overview_armed_ = true;
    // always on the manager's thread (g_main_context_invoke could run it here)
    GSource* s = g_idle_source_new();
    g_source_set_callback(s, SessionManagerCalls::arm_overview, this, nullptr);
    g_source_attach(s, ctx_);
    g_source_unref(s);
}

void SessionManager::stop()
{
    std::lock_guard lk(mx_);
    if (loop_) {
        g_main_loop_quit(loop_);
        if (thread_.joinable())
            thread_.join();
        g_main_loop_unref(loop_);
        loop_ = nullptr;
    }
    if (overview_timer_) {
        g_source_destroy(overview_timer_);
        g_source_unref(overview_timer_);
        overview_timer_ = nullptr;
    }
    if (bus_) {
        if (dialog_signal_)
            g_dbus_connection_signal_unsubscribe(bus_, dialog_signal_);
        for (auto& o : objects_)
            if (o)
                g_dbus_connection_unregister_object(bus_, o);
        g_object_unref(bus_);
        bus_ = nullptr;
    }
    dialog_signal_ = 0;
    objects_[0] = objects_[1] = 0;
    if (ctx_) {
        // let pending callbacks of the connection run and drop their refs
        while (g_main_context_iteration(ctx_, FALSE)) {
        }
        g_main_context_unref(ctx_);
        ctx_ = nullptr;
    }
}

void SessionManager::logout(unsigned mode)
{
    if (mode != 0) {
        LOG_INFO("log out (mode %u)", mode);
        confirmed();
        return;
    }
    // Ask through the shell's dialog; its answer comes as a signal. Type 0
    // is the log out dialog, no inhibitors.
    LOG_INFO("log out: asking the user to confirm");
    g_dbus_connection_call(bus_, kShellName, kDialogPath, kDialogIface, "Open",
                           g_variant_new("(uuuao)", 0u, 0u, kConfirmSeconds, nullptr), nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, SessionManagerCalls::opened, this);
}

void SessionManager::confirmed()
{
    if (logged_out_.exchange(true))
        return;
    if (on_logout_)
        on_logout_();
}

}  // namespace urdp
