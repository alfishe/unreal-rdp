// SPDX-License-Identifier: GPL-3.0-or-later
// BusForward between two private D-Bus daemons: a service owns a name on the
// source bus, callers on the target bus reach it through the forward
// (replies, errors, one-way calls, signals), and the forward neither takes a
// name the source has no owner for nor one the target already has.
#include "session/bus_forward.h"

#include <gio/gio.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "check.h"

using namespace urdp;

namespace {

constexpr const char* kName = "org.example.Svc";
constexpr const char* kPath = "/org/example/Svc";
constexpr const char* kIface = "org.example.Svc";
constexpr const char* kXml =
    "<node><interface name='org.example.Svc'>"
    "<method name='Echo'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='Fail'/>"
    "<method name='Poke'/>"
    "<method name='Emit'><arg type='s' direction='in'/></method>"
    "<signal name='Changed'><arg type='s'/></signal>"
    "</interface></node>";

GDBusConnection* connect(const std::string& address)
{
    return g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, nullptr);
}

bool has_owner(GDBusConnection* c, const char* name)
{
    GVariant* r = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", name),
                                              G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    gboolean has = FALSE;
    if (r) {
        g_variant_get(r, "(b)", &has);
        g_variant_unref(r);
    }
    return has;
}

// The service, on its own thread and main context (the test calls it
// synchronously from the main thread).
struct Service
{
    std::string address;
    GMainContext* ctx = nullptr;
    GMainLoop* loop = nullptr;
    GDBusConnection* conn = nullptr;
    std::thread thread;
    std::atomic<int> pokes{0};
    std::atomic<bool> ready{false};
    unsigned owner = 0;

    void start(const std::string& addr)
    {
        address = addr;
        ctx = g_main_context_new();
        loop = g_main_loop_new(ctx, FALSE);
        thread = std::thread([this] {
            g_main_context_push_thread_default(ctx);
            conn = connect(address);
            GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kXml, nullptr);
            static const GDBusInterfaceVTable vtable = {
                [](GDBusConnection* c, const char*, const char*, const char*, const char* method, GVariant* params,
                   GDBusMethodInvocation* inv, gpointer data) {
                    auto* self = static_cast<Service*>(data);
                    const std::string m = method;
                    if (m == "Echo") {
                        const char* s = nullptr;
                        g_variant_get(params, "(&s)", &s);
                        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", s));
                    } else if (m == "Fail") {
                        g_dbus_method_invocation_return_dbus_error(inv, "org.example.Error.Nope", "nope");
                    } else if (m == "Poke") {
                        self->pokes++;
                        g_dbus_method_invocation_return_value(inv, nullptr);
                    } else {
                        const char* s = nullptr;
                        g_variant_get(params, "(&s)", &s);
                        g_dbus_connection_emit_signal(c, nullptr, kPath, kIface, "Changed", g_variant_new("(s)", s),
                                                      nullptr);
                        g_dbus_method_invocation_return_value(inv, nullptr);
                    }
                },
                nullptr, nullptr, {}};
            g_dbus_connection_register_object(conn, kPath, info->interfaces[0], &vtable, this, nullptr, nullptr);
            g_dbus_node_info_unref(info);
            GVariant* r = g_dbus_connection_call_sync(
                conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                g_variant_new("(su)", kName, 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
                nullptr);
            if (r)
                g_variant_unref(r);
            ready = true;
            g_main_loop_run(loop);
            g_dbus_connection_close_sync(conn, nullptr, nullptr);
            g_object_unref(conn);
            g_main_context_pop_thread_default(ctx);
        });
        while (!ready)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    void stop()
    {
        GSource* quit = g_idle_source_new();
        g_source_set_callback(
            quit,
            [](gpointer l) -> gboolean {
                g_main_loop_quit(static_cast<GMainLoop*>(l));
                return G_SOURCE_REMOVE;
            },
            loop, nullptr);
        g_source_attach(quit, ctx);
        g_source_unref(quit);
        thread.join();
        g_main_loop_unref(loop);
        g_main_context_unref(ctx);
    }
};

GVariant* call(GDBusConnection* c, const char* method, GVariant* args, std::string* error = nullptr,
               int timeout_ms = 5000)
{
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, kName, kPath, kIface, method, args, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &err);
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

double ms_since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void run(const std::string& source, const std::string& target)
{
    GDBusConnection* client = connect(target);
    CHECK(client != nullptr);

    // no owner on the source: nothing taken on the target
    {
        BusForward fwd;
        CHECK(!fwd.start(source, target, kName));
        CHECK(!fwd.running());
        CHECK(!has_owner(client, kName));
    }

    Service svc;
    svc.start(source);
    {
        BusForward fwd;
        CHECK(fwd.start(source, target, kName, 3000));
        CHECK(has_owner(client, kName));

        // a reply
        GVariant* r = call(client, "Echo", g_variant_new("(s)", "hello"));
        CHECK(r != nullptr);
        if (r) {
            const char* s = nullptr;
            g_variant_get(r, "(&s)", &s);
            CHECK(std::string(s) == "hello");
            g_variant_unref(r);
        }
        // an error, its name and text kept
        std::string error;
        CHECK(call(client, "Fail", nullptr, &error) == nullptr);
        CHECK(error == "org.example.Error.Nope");
        // a method the service does not have: its error, not a timeout
        error.clear();
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(call(client, "Nothing", nullptr, &error) == nullptr);
        CHECK(error == "org.freedesktop.DBus.Error.UnknownMethod");
        CHECK(ms_since(t0) < 1000);

        // a one-way call arrives
        g_dbus_connection_call(client, kName, kPath, kIface, "Poke", nullptr, nullptr,
                               G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
        CHECK(wait_for([&] { return svc.pokes.load() == 1; }));
        // and leaves nothing waiting for a reply that will not come
        CHECK(wait_for([&] { return fwd.pending() == 0; }));

        // the service's signals reach the target bus, from the name's owner
        std::string got;
        const unsigned sub = g_dbus_connection_signal_subscribe(
            client, kName, kIface, "Changed", kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* params,
               gpointer data) {
                const char* s = nullptr;
                g_variant_get(params, "(&s)", &s);
                *static_cast<std::string*>(data) = s;
            },
            &got, nullptr);
        r = call(client, "Emit", g_variant_new("(s)", "done"));
        if (r)
            g_variant_unref(r);
        CHECK(wait_for([&] { return got == "done"; }));
        g_dbus_connection_signal_unsubscribe(client, sub);

        // what a forward costs: 200 calls, a few milliseconds at most even
        // on a loaded host; a stall (a call waiting for a timeout) shows
        const auto t1 = std::chrono::steady_clock::now();
        int ok = 0;
        for (int i = 0; i < 200; i++) {
            if (GVariant* e = call(client, "Echo", g_variant_new("(s)", "x"))) {
                ok++;
                g_variant_unref(e);
            }
        }
        const double per_call = ms_since(t1) / 200;
        std::printf("forwarded call: %.3f ms\n", per_call);
        CHECK_EQ(ok, 200);
        CHECK(per_call < 20);
        CHECK(fwd.calls() >= 205);

        // a second forward of the same name: taken, refused
        BusForward again;
        CHECK(!again.start(source, target, kName));

        // the owner leaves: callers get an error at once, not a timeout
        svc.stop();
        error.clear();
        const auto t2 = std::chrono::steady_clock::now();
        CHECK(call(client, "Echo", g_variant_new("(s)", "x"), &error, 20000) == nullptr);
        std::printf("call with the owner gone: %s after %.0f ms\n", error.c_str(), ms_since(t2));
        CHECK(ms_since(t2) < 2000);

        fwd.stop();
        CHECK(!fwd.running());
        CHECK(wait_for([&] { return !has_owner(client, kName); }));
    }
    g_object_unref(client);
}

}  // namespace

int main()
{
    GTestDBus* a = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(a);
    const char* source = g_test_dbus_get_bus_address(a);
    if (!source) {
        std::printf("skipped: no dbus-daemon\n");
        g_object_unref(a);
        return 77;
    }
    const std::string src = source;
    GTestDBus* b = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(b);
    const std::string target = g_test_dbus_get_bus_address(b);

    run(src, target);

    g_test_dbus_down(b);
    g_object_unref(b);
    g_test_dbus_down(a);
    g_object_unref(a);
    return test_result();
}
