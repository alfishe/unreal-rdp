// SPDX-License-Identifier: GPL-3.0-or-later
// SessionManager on a private D-Bus daemon, called the way gnome-shell
// calls gnome-session, with a stand-in for the shell's end session dialog.
#include "session/session_manager.h"

#include <gio/gio.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "check.h"

using namespace urdp;

namespace {

constexpr const char* kDialogIface = "org.gnome.SessionManager.EndSessionDialog";
constexpr const char* kDialogPath = "/org/gnome/SessionManager/EndSessionDialog";

GDBusConnection* connect(const std::string& address)
{
    return g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, nullptr);
}

// Calls a method of the session manager; null on a D-Bus error (its name in
// *error if given).
GVariant* call(GDBusConnection* c, const char* path, const char* iface, const char* method, GVariant* args,
               std::string* error = nullptr)
{
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, "org.gnome.SessionManager", path, iface, method, args, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
    if (!r && err) {
        if (error) {
            gchar* name = g_dbus_error_get_remote_error(err);
            *error = name ? name : err->message;
            g_free(name);
        }
        g_error_free(err);
    }
    return r;
}

// Runs the default main context until pred() or about two seconds.
template <typename F>
bool wait_for(F pred)
{
    for (int i = 0; i < 200 && !pred(); i++) {
        while (g_main_context_iteration(nullptr, FALSE)) {
        }
        g_usleep(10000);
    }
    return pred();
}

// The shell's end session dialog: records Open calls.
struct FakeDialog
{
    GDBusConnection* conn = nullptr;
    unsigned object = 0;
    int opened = 0;
    guint32 type = 99, seconds = 0;

    bool start(const std::string& address)
    {
        conn = connect(address);
        static const char* xml =
            "<node><interface name='org.gnome.SessionManager.EndSessionDialog'>"
            "<method name='Open'><arg type='u' direction='in'/><arg type='u' direction='in'/>"
            "<arg type='u' direction='in'/><arg type='ao' direction='in'/></method>"
            "<signal name='ConfirmedLogout'/><signal name='Canceled'/>"
            "</interface></node>";
        GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(xml, nullptr);
        static const GDBusInterfaceVTable vt{
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* args,
               GDBusMethodInvocation* inv, gpointer user) {
                auto* self = static_cast<FakeDialog*>(user);
                guint32 ts = 0;
                g_variant_get(args, "(uuu@ao)", &self->type, &ts, &self->seconds, nullptr);
                self->opened++;
                g_dbus_method_invocation_return_value(inv, nullptr);
            },
            nullptr, nullptr, {}};
        object = g_dbus_connection_register_object(conn, kDialogPath, info->interfaces[0], &vt, this, nullptr,
                                                   nullptr);
        g_dbus_node_info_unref(info);
        GVariant* r = g_dbus_connection_call_sync(
            conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.gnome.Shell", 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000,
            nullptr, nullptr);
        guint32 reply = 0;
        if (r) {
            g_variant_get(r, "(u)", &reply);
            g_variant_unref(r);
        }
        return object && reply == 1;
    }
    void emit(const char* signal)
    {
        g_dbus_connection_emit_signal(conn, nullptr, kDialogPath, kDialogIface, signal, nullptr, nullptr);
        g_dbus_connection_flush_sync(conn, nullptr, nullptr);
    }
    ~FakeDialog()
    {
        if (conn) {
            if (object)
                g_dbus_connection_unregister_object(conn, object);
            g_dbus_connection_close_sync(conn, nullptr, nullptr);
            g_object_unref(conn);
        }
    }
};

void test_interface(const std::string& address)
{
    std::atomic<int> logouts{0};
    SessionManager m;
    CHECK(m.start(address, [&] { logouts++; }));
    // a second manager cannot take the name
    SessionManager other;
    CHECK(!other.start(address, [] {}));

    GDBusConnection* c = connect(address);
    CHECK(c != nullptr);
    GVariant* r = call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "CanShutdown", nullptr);
    CHECK(r != nullptr);
    if (r) {
        gboolean can = TRUE;
        g_variant_get(r, "(b)", &can);
        CHECK(!can);
        g_variant_unref(r);
    }
    r = call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "IsInhibited", g_variant_new("(u)", 1u));
    CHECK(r != nullptr);
    if (r) {
        gboolean inhibited = TRUE;
        g_variant_get(r, "(b)", &inhibited);
        CHECK(!inhibited);
        g_variant_unref(r);
    }
    std::string error;
    CHECK(!call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Shutdown", nullptr, &error));
    CHECK(error == "org.gnome.SessionManager.NotSupported");
    CHECK(!call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Reboot", nullptr, &error));
    r = call(c, "/org/gnome/SessionManager", "org.freedesktop.DBus.Properties", "Get",
             g_variant_new("(ss)", "org.gnome.SessionManager", "SessionIsActive"));
    CHECK(r != nullptr);
    if (r) {
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        CHECK(g_variant_get_boolean(v));
        g_variant_unref(v);
        g_variant_unref(r);
    }
    // presence: Do Not Disturb sets status 2 (busy)
    r = call(c, "/org/gnome/SessionManager/Presence", "org.gnome.SessionManager.Presence", "SetStatus",
             g_variant_new("(u)", 2u));
    CHECK(r != nullptr);
    if (r)
        g_variant_unref(r);
    r = call(c, "/org/gnome/SessionManager/Presence", "org.freedesktop.DBus.Properties", "Get",
             g_variant_new("(ss)", "org.gnome.SessionManager.Presence", "status"));
    CHECK(r != nullptr);
    if (r) {
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        CHECK_EQ(g_variant_get_uint32(v), 2u);
        g_variant_unref(v);
        g_variant_unref(r);
    }
    CHECK_EQ(logouts.load(), 0);

    // no confirmation: at once, and only once
    r = call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Logout", g_variant_new("(u)", 1u));
    CHECK(r != nullptr);
    if (r)
        g_variant_unref(r);
    CHECK(wait_for([&] { return logouts == 1; }));
    r = call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Logout", g_variant_new("(u)", 2u));
    if (r)
        g_variant_unref(r);
    g_usleep(100000);
    CHECK_EQ(logouts.load(), 1);
    m.stop();
    g_object_unref(c);
}

void test_confirmation(const std::string& address)
{
    std::atomic<int> logouts{0};
    SessionManager m;
    CHECK(m.start(address, [&] { logouts++; }));
    GDBusConnection* c = connect(address);
    {
        FakeDialog dialog;
        CHECK(dialog.start(address));
        // the user is asked: the log out dialog, with a countdown
        GVariant* r =
            call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Logout", g_variant_new("(u)", 0u));
        if (r)
            g_variant_unref(r);
        CHECK(wait_for([&] { return dialog.opened == 1; }));
        CHECK_EQ(dialog.type, 0u);
        CHECK_EQ(dialog.seconds, SessionManager::kConfirmSeconds);
        // canceled: nothing happens
        dialog.emit("Canceled");
        g_usleep(200000);
        CHECK_EQ(logouts.load(), 0);
        // asked again, confirmed
        r = call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Logout", g_variant_new("(u)", 0u));
        if (r)
            g_variant_unref(r);
        CHECK(wait_for([&] { return dialog.opened == 2; }));
        dialog.emit("ConfirmedLogout");
        CHECK(wait_for([&] { return logouts == 1; }));
    }
    m.stop();

    // a restarted manager (the next desktop), and no dialog to ask with:
    // the user chose Log Out, so it logs out
    CHECK(m.start(address, [&] { logouts++; }));
    GVariant* r =
        call(c, "/org/gnome/SessionManager", "org.gnome.SessionManager", "Logout", g_variant_new("(u)", 0u));
    if (r)
        g_variant_unref(r);
    CHECK(wait_for([&] { return logouts == 2; }));
    m.stop();
    g_object_unref(c);
}

// The shell's OverviewActive property: records what it is set to.
struct FakeShell
{
    GDBusConnection* conn = nullptr;
    unsigned object = 0;
    bool open = false;
    int closes = 0;

    bool start(const std::string& address)
    {
        conn = connect(address);
        static const char* xml = "<node><interface name='org.gnome.Shell'>"
                                 "<property name='OverviewActive' type='b' access='readwrite'/>"
                                 "</interface></node>";
        GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(xml, nullptr);
        static const GDBusInterfaceVTable vt{
            nullptr,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GError**,
               gpointer user) -> GVariant* {
                return g_variant_new_boolean(static_cast<FakeShell*>(user)->open);
            },
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* v, GError**,
               gpointer user) -> gboolean {
                auto* self = static_cast<FakeShell*>(user);
                self->open = g_variant_get_boolean(v);
                if (!self->open)
                    self->closes++;
                return TRUE;
            },
            {}};
        object = g_dbus_connection_register_object(conn, "/org/gnome/Shell", info->interfaces[0], &vt, this,
                                                   nullptr, nullptr);
        g_dbus_node_info_unref(info);
        GVariant* r = g_dbus_connection_call_sync(
            conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.gnome.Shell", 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000,
            nullptr, nullptr);
        guint32 reply = 0;
        if (r) {
            g_variant_get(r, "(u)", &reply);
            g_variant_unref(r);
        }
        return object && reply == 1;
    }
    ~FakeShell()
    {
        if (conn) {
            if (object)
                g_dbus_connection_unregister_object(conn, object);
            g_dbus_connection_close_sync(conn, nullptr, nullptr);
            g_object_unref(conn);
        }
    }
};

// The overview the shell's startup animation keeps is closed once the
// desktop has its first monitor; not before, and not with the A/B switch.
void test_startup_overview(const std::string& address)
{
    FakeShell shell;
    CHECK(shell.start(address));
    SessionManager m;
    CHECK(m.start(address, [] {}));
    // no monitor yet: the shell's overview is left alone
    shell.open = true;
    wait_for([] { return false; });
    CHECK(shell.open);
    CHECK_EQ(shell.closes, 0);
    // the first monitor: closed
    m.first_monitor();
    CHECK(wait_for([&] { return !shell.open; }));
    // opened again in the window (the animation ran late): closed again
    shell.open = true;
    CHECK(wait_for([&] { return !shell.open; }));
    m.stop();

    // the next desktop's manager watches again
    shell.open = true;
    CHECK(m.start(address, [] {}));
    m.first_monitor();
    CHECK(wait_for([&] { return !shell.open; }));
    m.stop();

    // A/B: left open
    setenv("URDP_AB_STARTUP_OVERVIEW", "1", 1);
    shell.open = true;
    const int closes = shell.closes;
    CHECK(m.start(address, [] {}));
    m.first_monitor();
    wait_for([] { return false; });
    CHECK(shell.open);
    CHECK_EQ(shell.closes, closes);
    m.stop();
    unsetenv("URDP_AB_STARTUP_OVERVIEW");
}

}  // namespace

int main()
{
    GTestDBus* bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    const char* address = g_test_dbus_get_bus_address(bus);
    if (!address) {
        std::printf("skipped: no dbus-daemon\n");
        g_object_unref(bus);
        return 0;
    }
    test_interface(address);
    test_confirmation(address);
    test_startup_overview(address);
    g_test_dbus_down(bus);
    g_object_unref(bus);
    return test_result();
}
