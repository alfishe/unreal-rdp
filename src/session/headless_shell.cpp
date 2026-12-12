// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/headless_shell.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gio/gio.h>

#include "session/bus_forward.h"
#include "session/desktop_session.h"
#include "session/runtime_files.h"
#include "session/session_procs.h"
#include "util/log.h"

namespace urdp {
namespace {

std::vector<std::string> data_dirs()
{
    std::vector<std::string> dirs;
    const char* env = std::getenv("XDG_DATA_DIRS");
    std::string_view v = env && *env ? env : "/usr/local/share:/usr/share";
    while (!v.empty()) {
        const size_t p = v.find(':');
        if (p != 0)
            dirs.emplace_back(v.substr(0, p));
        if (p == std::string_view::npos)
            break;
        v.remove_prefix(p + 1);
    }
    return dirs;
}

// The session the user picked at the login screen, from AccountsService
// (its files are readable by root only, the D-Bus property by everyone).
std::string accounts_session()
{
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    if (!bus)
        return {};
    std::string out;
    GVariant* r = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts",
        "FindUserById", g_variant_new("(x)", static_cast<gint64>(getuid())), G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) {
        const char* path = nullptr;
        g_variant_get(r, "(&o)", &path);
        GVariant* p = g_dbus_connection_call_sync(
            bus, "org.freedesktop.Accounts", path, "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", "org.freedesktop.Accounts.User", "Session"),
            G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
        if (p) {
            GVariant* v = nullptr;
            g_variant_get(p, "(v)", &v);
            if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
                out = g_variant_get_string(v, nullptr);
            g_variant_unref(v);
            g_variant_unref(p);
        }
        g_variant_unref(r);
    }
    g_object_unref(bus);
    return out;
}

// The desktop to run: session files from wayland-sessions, the first data
// dir that has a name wins (like the display manager).
std::optional<DesktopSession> find_desktop(const std::string& wanted)
{
    namespace fs = std::filesystem;
    std::vector<std::string> names;
    std::vector<DesktopSession> sessions;
    for (const auto& dir : data_dirs()) {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(fs::path(dir) / "wayland-sessions", ec)) {
            if (e.path().extension() != ".desktop")
                continue;
            const std::string name = e.path().stem().string();
            if (std::find(names.begin(), names.end(), name) != names.end())
                continue;
            std::ifstream f(e.path());
            std::stringstream ss;
            ss << f.rdbuf();
            if (auto d = parse_session_file(name, ss.str())) {
                names.push_back(name);
                sessions.push_back(std::move(*d));
            }
        }
    }
    const std::string pick = pick_session(wanted.empty() ? accounts_session() : wanted, names);
    for (auto& s : sessions)
        if (s.name == pick)
            return s;
    return std::nullopt;
}

bool shell_mode_exists(const std::string& mode)
{
    std::error_code ec;
    for (const auto& dir : data_dirs())
        if (std::filesystem::exists(std::filesystem::path(dir) / "gnome-shell/modes" / (mode + ".json"), ec))
            return true;
    return false;
}

bool name_has_owner(const std::string& address, const char* name)
{
    GError* err = nullptr;
    GDBusConnection* bus = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &err);
    if (!bus) {
        g_error_free(err);
        return false;
    }
    GVariant* r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "NameHasOwner",
                                              g_variant_new("(s)", name), G_VARIANT_TYPE("(b)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    gboolean owned = FALSE;
    if (r) {
        g_variant_get(r, "(b)", &owned);
        g_variant_unref(r);
    }
    g_object_unref(bus);
    return owned;
}

// Services started by D-Bus activation (gnome-terminal-server, portals) get
// the bus daemon's environment, which predates the compositor. gnome-session
// normally fills it in; there is none here.
bool update_activation_environment(const std::string& address,
                                   const std::vector<std::pair<std::string, std::string>>& vars)
{
    GError* err = nullptr;
    GDBusConnection* bus = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &err);
    if (!bus) {
        LOG_ERR("D-Bus connect: %s", err->message);
        g_error_free(err);
        return false;
    }
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{ss}"));
    for (const auto& [k, v] : vars)
        g_variant_builder_add(&b, "{ss}", k.c_str(), v.c_str());
    GVariant* r = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "UpdateActivationEnvironment", g_variant_new("(a{ss})", &b), nullptr,
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
    if (r)
        g_variant_unref(r);
    else {
        LOG_ERR("UpdateActivationEnvironment: %s", err->message);
        g_error_free(err);
    }
    g_object_unref(bus);
    return r != nullptr;
}

}  // namespace

HeadlessShell::~HeadlessShell() { stop(); }

bool HeadlessShell::start(const std::string& wayland_display, const std::string& desktop, const std::string& profile,
                          SessionForwards forwards)
{
    const std::optional<DesktopSession> session = find_desktop(desktop);
    std::string mode_arg;
    if (session) {
        if (!session->shell_mode.empty() && shell_mode_exists(session->shell_mode))
            mode_arg = " --mode=" + session->shell_mode;
        LOG_INFO("desktop session %s (%s%s)", session->name.c_str(),
                 session->current_desktop.empty() ? "no desktop names" : session->current_desktop.c_str(),
                 mode_arg.c_str());
    } else {
        LOG_WARN("no desktop session file found, running plain gnome-shell");
    }

    // Everything the child needs is prepared before fork(): the server is
    // multi-threaded, so the child may only call async-signal-safe functions.
    std::vector<std::string> inherited;
    for (char** e = environ; *e; e++)
        inherited.emplace_back(*e);
    SessionEnvironment env = session_environment(inherited, session, wayland_display, profile);
    for (const auto& e : env.dropped_locales)
        LOG_WARN("session environment: %s left out, no such locale here", e.c_str());
    for (const auto& [name, value] : env.activation) {
        if (name != "CHROME_CONFIG_HOME")
            continue;
        std::error_code ec;
        std::filesystem::create_directories(value, ec);
        std::filesystem::permissions(value, std::filesystem::perms::owner_all, ec);
        LOG_INFO("browser profiles of the session in %s", value.c_str());
    }
    // the tag every process of the session inherits (session_procs.h); one
    // from a session the server itself runs in is not ours
    tag_ = session_tag(wayland_display);
    std::erase_if(env.shell, [](const std::string& e) { return e.starts_with(std::string(kSessionTagVar) + "="); });
    env.shell.push_back(tag_);
    std::vector<char*> envp;
    for (auto& e : env.shell)
        envp.push_back(e.data());
    envp.push_back(nullptr);
    // The shell must not outlive the server, even one killed with SIGKILL
    // that cannot stop it. fd 4 is the read end of a pipe whose only write
    // end the server holds: when the server is gone, a reader in the session
    // sees end of file and stops everything of the session (the shell, the
    // bus and what it started: some, like ibus-daemon, make their own
    // process group, some, like Chrome's crash handlers, their own session;
    // session_procs.h). The reader ignores SIGTERM (it must outlive the
    // session's): once the shell has exited it is stopped with SIGKILL, else
    // it stays its 5 s and the server's stop() waits for it.
    std::string script =
        "printf '%s\\n' \"$DBUS_SESSION_BUS_ADDRESS\" >&3; exec 3>&-; "
        "gnome-shell --headless --wayland --no-x11 --wayland-display=" +
        wayland_display + mode_arg +
        " 4<&- & s=$!; " +
        session_watch_script(tag_) +
        "exec 4<&-; "
        "wait $s; st=$?; kill -KILL $r 2>/dev/null; exit $st";
    char arg0[] = "dbus-run-session";
    char arg1[] = "--";
    char arg2[] = "sh";
    char arg3[] = "-c";
    char* argv[] = {arg0, arg1, arg2, arg3, script.data(), nullptr};

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0)
        return false;
    int alive[2];
    if (pipe2(alive, O_CLOEXEC) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    // fds 3 and 4 in the child: dup2 to a different number drops
    // close-on-exec, so first move both out of the way of 3 and 4
    const int addr_fd = fcntl(pipefd[1], F_DUPFD_CLOEXEC, 5);
    const int watch_fd = fcntl(alive[0], F_DUPFD_CLOEXEC, 5);
    close(pipefd[1]);
    close(alive[0]);
    alive_fd_ = alive[1];
    wayland_display_ = wayland_display;
    pid_ = addr_fd < 0 || watch_fd < 0 ? -1 : fork();
    if (pid_ < 0) {
        LOG_ERR("fork: %s", strerror(errno));
        close(pipefd[0]);
        if (addr_fd >= 0)
            close(addr_fd);
        if (watch_fd >= 0)
            close(watch_fd);
        stop();
        return false;
    }
    if (pid_ == 0) {
        // The server blocks SIGINT/SIGTERM/SIGUSR1 (one thread takes them
        // with sigwait) and ignores SIGPIPE; a blocked mask and ignored
        // signals survive exec, so without this every process of the session
        // would ignore the SIGTERM of stop() and only die by its SIGKILL
        // (no clean exit: sockets and data directories left behind).
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        signal(SIGPIPE, SIG_DFL);
        setsid();
        dup2(addr_fd, 3);
        dup2(watch_fd, 4);
        execvpe(argv[0], argv, envp.data());
        _exit(127);
    }
    close(addr_fd);
    close(watch_fd);

    std::string addr;
    char buf[512];
    pollfd pfd{pipefd[0], POLLIN, 0};
    while (addr.find('\n') == std::string::npos && poll(&pfd, 1, 10000) > 0) {
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n <= 0)
            break;
        addr.append(buf, static_cast<size_t>(n));
    }
    close(pipefd[0]);
    if (addr.find('\n') == std::string::npos) {
        LOG_ERR("headless shell did not start a session bus");
        stop();
        return false;
    }
    bus_address_ = addr.substr(0, addr.find('\n'));
    // before anything of the session asks for it (the portal does at its
    // start): the session's bus would activate gnome-keyring, which hands
    // the work to the user's running daemon and leaves the name unowned, so
    // every caller waits for the bus timeout; and the document portal, which
    // cannot mount its file system where the user's has it (bus_forward.h)
    gchar* user_bus = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    const auto serve = [&](bool on, const char* name, const char* what, const char* option,
                           std::unique_ptr<BusForward>& fwd) {
        if (!on) {
            LOG_INFO("%s not forwarded (%s)", what, option);
        } else if (!user_bus) {
            LOG_INFO("no session bus of our own: the session's bus provides the %s", what);
        } else {
            fwd = std::make_unique<BusForward>();
            if (!fwd->start(user_bus, bus_address_, name))
                fwd.reset();
        }
    };
    serve(forwards.secrets, "org.freedesktop.secrets", "secret service", "--no-secrets-forward", secrets_);
    serve(forwards.documents, "org.freedesktop.portal.Documents", "document portal", "--no-documents-forward",
          documents_);
    g_free(user_bus);

    const uint64_t deadline = now_ns() + 30'000'000'000ULL;
    while (!name_has_owner(bus_address_, "org.gnome.Mutter.ScreenCast")) {
        int status = 0;
        if (waitpid(pid_, &status, WNOHANG) == pid_) {
            LOG_ERR("headless shell exited during startup");
            pid_ = -1;
            return false;
        }
        if (now_ns() > deadline) {
            LOG_ERR("headless shell did not provide ScreenCast in time");
            stop();
            return false;
        }
        usleep(100000);
    }
    // No Xwayland: with X11 enabled, mutter 46 headless stops serving D-Bus
    // once Xwayland starts before there is a monitor (RemoteDesktop
    // CreateSession times out).
    update_activation_environment(bus_address_, env.activation);
    LOG_INFO("headless gnome-shell: session %d, wayland display %s, bus %s",
             static_cast<int>(pid_), wayland_display.c_str(), bus_address_.c_str());
    return true;
}

void HeadlessShell::stop()
{
    documents_.reset();
    secrets_.reset();
    if (alive_fd_ >= 0) {
        close(alive_fd_);
        alive_fd_ = -1;
    }
    if (pid_ <= 0)
        return;
    // the child called setsid(): its pid is the session id
    const pid_t sid = pid_;
    bool reaped = false;
    bool stopped = false;
    signal_session(sid, tag_, SIGTERM);
    for (int i = 0; i < 50 && !stopped; i++) {
        reaped = reaped || waitpid(pid_, nullptr, WNOHANG) == pid_;
        stopped = reaped && session_members(sid, tag_).empty();
        if (!stopped)
            usleep(100000);
    }
    if (!stopped)
        LOG_WARN("headless gnome-shell: session %d did not stop in 5 s of SIGTERM, killing it", static_cast<int>(sid));
    signal_session(sid, tag_, SIGKILL);
    if (!reaped)
        waitpid(pid_, nullptr, 0);
    pid_ = -1;
    // killed ones still hold their files a moment (the lock of the socket)
    for (int i = 0; i < 20 && !session_members(sid, tag_).empty(); i++)
        usleep(100000);
    // the shell and the bus leave their sockets behind (runtime_files.h)
    if (const char* dir = getenv("XDG_RUNTIME_DIR"); dir && *dir && !wayland_display_.empty()) {
        if (!remove_locked_socket(dir, wayland_display_))
            LOG_WARN("wayland socket %s/%s still in use, left", dir, wayland_display_.c_str());
    }
    if (!bus_address_.empty() && !remove_bus_socket(bus_address_))
        LOG_WARN("bus socket of %s still in use, left", bus_address_.c_str());
}

}  // namespace urdp
