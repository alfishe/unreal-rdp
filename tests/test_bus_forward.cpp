// SPDX-License-Identifier: GPL-3.0-or-later
// BusForward between two private D-Bus daemons: a service owns a name on the
// source bus, callers on the target bus reach it through the forward
// (replies, errors, one-way calls, signals, file descriptors both ways), a
// name the source can start (D-Bus activation: this binary with
// --serve-activated) is started, and the forward neither takes a name the
// source has no owner for nor one the target already has.
#include "session/bus_forward.h"

#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include "check.h"

using namespace urdp;

namespace {

constexpr const char* kName = "org.example.Svc";
constexpr const char* kActivated = "org.example.Activated";  // started by the source bus
constexpr const char* kPath = "/org/example/Svc";
constexpr const char* kIface = "org.example.Svc";
constexpr const char* kXml =
    "<node><interface name='org.example.Svc'>"
    "<method name='Echo'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='Fail'/>"
    "<method name='Poke'/>"
    "<method name='Emit'><arg type='s' direction='in'/></method>"
    "<method name='Size'><arg type='h' direction='in'/><arg type='t' direction='out'/></method>"
    "<method name='Open'><arg type='s' direction='in'/><arg type='h' direction='out'/></method>"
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
    std::string name = kName;
    std::string address;
    GMainContext* ctx = nullptr;
    GMainLoop* loop = nullptr;
    GDBusConnection* conn = nullptr;
    std::thread thread;
    std::atomic<int> pokes{0};
    std::atomic<bool> ready{false};
    std::atomic<bool> closed{false};  // the bus went away
    unsigned owner = 0;

    void start(const std::string& addr)
    {
        address = addr;
        ctx = g_main_context_new();
        loop = g_main_loop_new(ctx, FALSE);
        thread = std::thread([this] {
            g_main_context_push_thread_default(ctx);
            conn = connect(address);
            g_signal_connect(conn, "closed", G_CALLBACK(+[](GDBusConnection*, gboolean, GError*, gpointer data) {
                                 static_cast<Service*>(data)->closed = true;
                             }),
                             this);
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
                    } else if (m == "Size") {
                        // the size of the file whose descriptor came along
                        gint32 h = -1;
                        g_variant_get(params, "(h)", &h);
                        GUnixFDList* fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(inv));
                        const int fd = fds ? g_unix_fd_list_get(fds, h, nullptr) : -1;
                        struct stat st{};
                        if (fd < 0 || fstat(fd, &st) != 0) {
                            g_dbus_method_invocation_return_dbus_error(inv, "org.example.Error.NoFd", "no fd");
                        } else {
                            g_dbus_method_invocation_return_value(inv, g_variant_new("(t)", guint64(st.st_size)));
                        }
                        if (fd >= 0)
                            close(fd);
                    } else if (m == "Open") {
                        // a descriptor of the file at the path, in the reply
                        const char* path = nullptr;
                        g_variant_get(params, "(&s)", &path);
                        const int fd = open(path, O_RDONLY | O_CLOEXEC);
                        GUnixFDList* fds = g_unix_fd_list_new();
                        const int h = g_unix_fd_list_append(fds, fd, nullptr);
                        close(fd);
                        g_dbus_method_invocation_return_value_with_unix_fd_list(inv, g_variant_new("(h)", h), fds);
                        g_object_unref(fds);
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
                g_variant_new("(su)", name.c_str(), 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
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
               int timeout_ms = 5000, const char* name = kName, GUnixFDList* fds_in = nullptr,
               GUnixFDList** fds_out = nullptr)
{
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(c, name, kPath, kIface, method, args, nullptr,
                                                                G_DBUS_CALL_FLAGS_NONE, timeout_ms, fds_in,
                                                                fds_out, nullptr, &err);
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

        // a descriptor in the call reaches the service
        char tmpl[] = "/tmp/urdp-bus-forward-XXXXXX";
        const int tmp = mkstemp(tmpl);
        CHECK(tmp >= 0);
        CHECK(write(tmp, "12345", 5) == 5);
        GUnixFDList* in = g_unix_fd_list_new();
        const int h = g_unix_fd_list_append(in, tmp, nullptr);
        error.clear();
        r = call(client, "Size", g_variant_new("(h)", h), &error, 5000, kName, in);
        g_object_unref(in);
        CHECK(r != nullptr);
        if (r) {
            guint64 size = 0;
            g_variant_get(r, "(t)", &size);
            CHECK_EQ(size, guint64(5));
            g_variant_unref(r);
        } else {
            std::printf("Size: %s\n", error.c_str());
        }
        // and one in the reply reaches the caller
        GUnixFDList* out = nullptr;
        r = call(client, "Open", g_variant_new("(s)", tmpl), nullptr, 5000, kName, nullptr, &out);
        CHECK(r != nullptr);
        CHECK(out != nullptr && g_unix_fd_list_get_length(out) == 1);
        if (r && out && g_unix_fd_list_get_length(out) == 1) {
            gint32 oh = -1;
            g_variant_get(r, "(h)", &oh);
            const int fd = g_unix_fd_list_get(out, oh, nullptr);
            char buf[8] = {};
            CHECK(fd >= 0 && pread(fd, buf, sizeof buf, 0) == 5 && std::memcmp(buf, "12345", 5) == 0);
            if (fd >= 0)
                close(fd);
        }
        if (r)
            g_variant_unref(r);
        if (out)
            g_object_unref(out);
        close(tmp);
        unlink(tmpl);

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

    // a name nobody owns yet but the source can start: started, forwarded
    {
        GDBusConnection* src = connect(source);
        CHECK(!has_owner(src, kActivated));
        BusForward fwd;
        CHECK(fwd.start(source, target, kActivated, 3000));
        CHECK(has_owner(src, kActivated));
        GVariant* r = call(client, "Echo", g_variant_new("(s)", "started"), nullptr, 5000, kActivated);
        CHECK(r != nullptr);
        if (r) {
            const char* s = nullptr;
            g_variant_get(r, "(&s)", &s);
            CHECK(std::string(s) == "started");
            g_variant_unref(r);
        }
        fwd.stop();
        g_object_unref(src);
    }
    g_object_unref(client);
}

// --serve-activated: the service the source bus starts for kActivated, until
// that bus goes away
int serve_activated()
{
    const char* address = getenv("DBUS_STARTER_ADDRESS");
    if (!address)
        return 1;
    Service svc;
    svc.name = kActivated;
    svc.start(address);
    while (!svc.closed)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    svc.stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--serve-activated") == 0)
        return serve_activated();

    // the source bus starts this binary for kActivated
    char self[PATH_MAX] = {};
    if (!realpath(argv[0], self)) {
        std::printf("cannot resolve %s\n", argv[0]);
        return 1;
    }
    gchar* dir = g_dir_make_tmp("urdp-bus-forward-XXXXXX", nullptr);
    std::ofstream(std::string(dir) + "/" + kActivated + ".service")
        << "[D-BUS Service]\nName=" << kActivated << "\nExec=" << self << " --serve-activated\n";

    GTestDBus* a = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_add_service_dir(a, dir);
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
    std::remove((std::string(dir) + "/" + kActivated + ".service").c_str());
    g_rmdir(dir);
    g_free(dir);
    return test_result();
}
