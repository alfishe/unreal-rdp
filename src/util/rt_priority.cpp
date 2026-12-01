// SPDX-License-Identifier: GPL-3.0-or-later
#include "util/rt_priority.h"

#include <gio/gio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <optional>

namespace urdp {

namespace {

constexpr const char* kName = "org.freedesktop.RealtimeKit1";
constexpr const char* kPath = "/org/freedesktop/RealtimeKit1";
constexpr int kTimeoutMs = 2000;

std::string take(GError* e)
{
    std::string s = e ? e->message : "unknown error";
    if (e)
        g_error_free(e);
    return s;
}

GDBusConnection* system_bus(std::string* err)
{
    GError* e = nullptr;
    GDBusConnection* c = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &e);
    if (!c)
        *err = "system bus: " + take(e);
    return c;
}

// an rtkit property: its value as an int64
std::optional<int64_t> property(GDBusConnection* c, const char* name, std::string* err)
{
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, kName, kPath, "org.freedesktop.DBus.Properties", "Get",
                                              g_variant_new("(ss)", kName, name), G_VARIANT_TYPE("(v)"),
                                              G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr, &e);
    if (!r) {
        *err = std::string("rtkit ") + name + ": " + take(e);
        return std::nullopt;
    }
    GVariant* v = nullptr;
    g_variant_get(r, "(v)", &v);
    std::optional<int64_t> out;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
        out = g_variant_get_int32(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
        out = g_variant_get_int64(v);
    else
        *err = std::string("rtkit ") + name + ": unexpected type";
    g_variant_unref(v);
    g_variant_unref(r);
    return out;
}

bool call(GDBusConnection* c, const char* method, GVariant* args, std::string* err)
{
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, kName, kPath, kName, method, args, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr, &e);
    if (!r) {
        *err = std::string("rtkit ") + method + ": " + take(e);
        return false;
    }
    g_variant_unref(r);
    return true;
}

}  // namespace

pid_t current_tid()
{
    return static_cast<pid_t>(syscall(SYS_gettid));
}

bool make_thread_realtime(pid_t tid, int priority, std::string* err)
{
    err->clear();
    GDBusConnection* c = system_bus(err);
    if (!c)
        return false;
    bool ok = false;
    const auto max_prio = property(c, "MaxRealtimePriority", err);
    const auto max_rttime = max_prio ? property(c, "RTTimeUSecMax", err) : std::nullopt;
    if (max_prio && max_rttime) {
        // rtkit refuses a process that could keep a realtime thread running
        // longer than its limit
        rlimit rl{};
        const rlim_t want = static_cast<rlim_t>(*max_rttime);
        if (getrlimit(RLIMIT_RTTIME, &rl) == 0 && (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > want)) {
            rl.rlim_cur = rl.rlim_max = want;
            if (setrlimit(RLIMIT_RTTIME, &rl) != 0)
                *err = "cannot lower RLIMIT_RTTIME";
        }
        if (err->empty()) {
            const uint32_t p = static_cast<uint32_t>(std::clamp<int64_t>(priority, 1, *max_prio));
            ok = call(c, "MakeThreadRealtime", g_variant_new("(tu)", static_cast<guint64>(tid), p), err);
        }
    }
    g_object_unref(c);
    return ok;
}

bool make_thread_high_priority(pid_t tid, int nice, std::string* err)
{
    err->clear();
    GDBusConnection* c = system_bus(err);
    if (!c)
        return false;
    bool ok = false;
    if (const auto min_nice = property(c, "MinNiceLevel", err)) {
        const int32_t n = static_cast<int32_t>(std::clamp<int64_t>(nice, *min_nice, 19));
        ok = call(c, "MakeThreadHighPriority", g_variant_new("(ti)", static_cast<guint64>(tid), n), err);
    }
    g_object_unref(c);
    return ok;
}

}  // namespace urdp
