// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/bus_forward.h"

#include <gio/gio.h>

#include "util/log.h"

namespace urdp {

// one method call waiting for its reply from the source bus
struct BusForward::Call
{
    BusForward* self;
    GDBusMessage* msg;  // the call as it came on the target bus
};

namespace {

struct Pending
{
    BusForward* self;
    GDBusMessage* msg;
};

GDBusConnection* connect(const std::string& address)
{
    GError* err = nullptr;
    GDBusConnection* c = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &err);
    if (!c) {
        LOG_WARN("bus forward: cannot connect to %s: %s", address.c_str(), err->message);
        g_error_free(err);
    }
    return c;
}

bool has_owner(GDBusConnection* c, const std::string& name)
{
    GVariant* r = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "NameHasOwner",
                                              g_variant_new("(s)", name.c_str()), G_VARIANT_TYPE("(b)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (!r)
        return false;
    gboolean has = FALSE;
    g_variant_get(r, "(b)", &has);
    g_variant_unref(r);
    return has;
}

// Asks the bus to start the service of `name` (D-Bus activation); true once
// it has an owner.
bool activate(GDBusConnection* c, const std::string& name)
{
    GVariant* r = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "StartServiceByName",
                                              g_variant_new("(su)", name.c_str(), 0u), G_VARIANT_TYPE("(u)"),
                                              G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, nullptr);
    if (!r)
        return false;
    g_variant_unref(r);
    return has_owner(c, name);
}

// The error a reply carries, as an error reply to `call`.
GDBusMessage* error_reply(GDBusMessage* call, GDBusMessage* reply)
{
    const char* name = g_dbus_message_get_error_name(reply);
    const char* text = "";
    GVariant* body = g_dbus_message_get_body(reply);
    if (body && g_variant_is_of_type(body, G_VARIANT_TYPE_TUPLE) && g_variant_n_children(body) > 0) {
        GVariant* first = g_variant_get_child_value(body, 0);
        if (g_variant_is_of_type(first, G_VARIANT_TYPE_STRING))
            text = g_variant_get_string(first, nullptr);
        GDBusMessage* out = g_dbus_message_new_method_error_literal(
            call, name ? name : "org.freedesktop.DBus.Error.Failed", text);
        g_variant_unref(first);
        return out;
    }
    return g_dbus_message_new_method_error_literal(call, name ? name : "org.freedesktop.DBus.Error.Failed",
                                                   text);
}

}  // namespace

BusForward::~BusForward()
{
    stop();
}

bool BusForward::start(const std::string& from, const std::string& to, const std::string& name,
                       int timeout_ms)
{
    stop();
    name_ = name;
    timeout_ms_ = timeout_ms;
    from_ = connect(from);
    to_ = from_ ? connect(to) : nullptr;
    if (!from_ || !to_ || !(has_owner(from_, name_) || activate(from_, name_))) {
        if (from_ && to_)
            LOG_INFO("bus forward: %s has no owner on %s, not forwarded", name_.c_str(), from.c_str());
        stop();
        return false;
    }
    ctx_ = g_main_context_new();
    loop_ = g_main_loop_new(ctx_, FALSE);

    // the owner's signals, delivered in our context (the thread default at
    // subscription), sent on the target bus as ours
    g_main_context_push_thread_default(ctx_);
    signals_ = g_dbus_connection_signal_subscribe(
        from_, name_.c_str(), nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char* path, const char* iface, const char* signal,
           GVariant* params, gpointer data) {
            auto* self = static_cast<BusForward*>(data);
            g_dbus_connection_emit_signal(self->to_, nullptr, path, iface, signal, params, nullptr);
        },
        this, nullptr);
    g_main_context_pop_thread_default(ctx_);

    // every method call that comes to us on the target bus; the filter runs
    // on GDBus's worker thread: the call is passed to our context
    filter_ = g_dbus_connection_add_filter(
        to_,
        [](GDBusConnection*, GDBusMessage* msg, gboolean incoming, gpointer data) -> GDBusMessage* {
            if (!incoming || g_dbus_message_get_message_type(msg) != G_DBUS_MESSAGE_TYPE_METHOD_CALL)
                return msg;
            auto* self = static_cast<BusForward*>(data);
            GSource* src = g_idle_source_new();
            g_source_set_priority(src, G_PRIORITY_DEFAULT);
            g_source_set_callback(
                src,
                [](gpointer p) -> gboolean {
                    auto* pending = static_cast<Pending*>(p);
                    pending->self->forward(pending->msg);
                    pending->msg = nullptr;
                    return G_SOURCE_REMOVE;
                },
                new Pending{self, msg},
                [](gpointer p) {
                    auto* pending = static_cast<Pending*>(p);
                    if (pending->msg)
                        g_object_unref(pending->msg);
                    delete pending;
                });
            g_source_attach(src, self->ctx_);
            g_source_unref(src);
            return nullptr;
        },
        this, nullptr);

    GVariant* r = g_dbus_connection_call_sync(
        to_, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", name_.c_str(), 4u /* DBUS_NAME_FLAG_DO_NOT_QUEUE */), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    guint32 got = 0;
    if (r) {
        g_variant_get(r, "(u)", &got);
        g_variant_unref(r);
    }
    if (got != 1 /* DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER */) {
        LOG_WARN("bus forward: %s is taken on %s, not forwarded", name_.c_str(), to.c_str());
        stop();
        return false;
    }
    thread_ = std::thread([this] { run(); });
    LOG_INFO("bus forward: %s of %s served on %s", name_.c_str(), from.c_str(), to.c_str());
    return true;
}

void BusForward::run()
{
    g_main_context_push_thread_default(ctx_);
    g_main_loop_run(loop_);
    g_main_context_pop_thread_default(ctx_);
}

void BusForward::forward(GDBusMessage* msg)
{
    calls_++;
    GError* err = nullptr;
    GDBusMessage* copy = g_dbus_message_copy(msg, &err);
    if (!copy) {
        g_dbus_connection_send_message(to_, g_dbus_message_new_method_error_literal(
                                                msg, "org.freedesktop.DBus.Error.Failed", err->message),
                                       G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr, nullptr);
        g_error_free(err);
        g_object_unref(msg);
        return;
    }
    g_dbus_message_set_sender(copy, nullptr);
    g_dbus_message_set_destination(copy, name_.c_str());
    if (g_dbus_message_get_flags(msg) & G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED) {
        g_dbus_connection_send_message(from_, copy, G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr, nullptr);
        g_object_unref(copy);
        g_object_unref(msg);
        return;
    }
    pending_++;
    g_dbus_connection_send_message_with_reply(
        from_, copy, G_DBUS_SEND_MESSAGE_FLAGS_NONE, timeout_ms_, nullptr, nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            auto* call = static_cast<Call*>(data);
            GError* e = nullptr;
            GDBusMessage* reply =
                g_dbus_connection_send_message_with_reply_finish(G_DBUS_CONNECTION(src), res, &e);
            GDBusMessage* out = nullptr;
            if (!reply) {
                gchar* name = g_dbus_error_encode_gerror(e);
                out = g_dbus_message_new_method_error_literal(call->msg, name, e->message);
                g_free(name);
                g_error_free(e);
            } else if (g_dbus_message_get_message_type(reply) == G_DBUS_MESSAGE_TYPE_ERROR) {
                out = error_reply(call->msg, reply);
            } else {
                out = g_dbus_message_new_method_reply(call->msg);
                if (GVariant* body = g_dbus_message_get_body(reply))
                    g_dbus_message_set_body(out, body);
                // the body's handles index the reply's descriptors
                if (GUnixFDList* fds = g_dbus_message_get_unix_fd_list(reply))
                    g_dbus_message_set_unix_fd_list(out, fds);
            }
            if (reply)
                g_object_unref(reply);
            g_dbus_connection_send_message(call->self->to_, out, G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr,
                                           nullptr);
            g_object_unref(out);
            g_object_unref(call->msg);
            call->self->pending_--;
            delete call;
        },
        new Call{this, msg});
    g_object_unref(copy);
}

void BusForward::stop()
{
    // no new calls, then the source's pending ones fail at once
    if (to_)
        g_dbus_connection_close_sync(to_, nullptr, nullptr);
    if (to_ && filter_)
        g_dbus_connection_remove_filter(to_, filter_);
    filter_ = 0;
    if (from_ && signals_)
        g_dbus_connection_signal_unsubscribe(from_, signals_);
    signals_ = 0;
    if (from_)
        g_dbus_connection_close_sync(from_, nullptr, nullptr);
    if (loop_) {
        // from inside the loop: a quit before the thread runs it is lost
        // (g_main_context_invoke() would run it here if the context is free)
        GSource* quit = g_idle_source_new();
        g_source_set_callback(
            quit,
            [](gpointer l) -> gboolean {
                g_main_loop_quit(static_cast<GMainLoop*>(l));
                return G_SOURCE_REMOVE;
            },
            loop_, nullptr);
        g_source_attach(quit, ctx_);
        g_source_unref(quit);
        if (thread_.joinable())
            thread_.join();
        // what the closing queued (failed replies, last calls)
        while (g_main_context_iteration(ctx_, FALSE)) {
        }
        g_main_loop_unref(loop_);
        loop_ = nullptr;
    }
    if (ctx_) {
        g_main_context_unref(ctx_);
        ctx_ = nullptr;
    }
    if (to_)
        g_object_unref(to_);
    if (from_)
        g_object_unref(from_);
    to_ = from_ = nullptr;
}

}  // namespace urdp
