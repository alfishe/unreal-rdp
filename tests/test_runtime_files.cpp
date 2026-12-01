// SPDX-License-Identifier: GPL-3.0-or-later
// The removal of the sockets sessions leave behind: a Wayland socket goes only
// when nobody holds its lock, a bus socket only when nobody listens on it.
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <string>

#include "check.h"
#include "session/runtime_files.h"

using namespace urdp;

namespace {

bool exists(const std::string& p)
{
    struct stat st{};
    return lstat(p.c_str(), &st) == 0;
}

// a Unix socket bound at `path`; listening or not (a dead server's file)
int bind_socket(const std::string& path, bool listening)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
    CHECK(bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
    if (listening)
        CHECK(listen(fd, 1) == 0);
    return fd;
}

void touch(const std::string& p)
{
    const int fd = open(p.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    close(fd);
}

// a Wayland display the way a compositor leaves it: the socket and its lock;
// `held`: the compositor still runs (the lock taken). Returns the lock's fd.
int make_display(const std::string& dir, const std::string& name, bool held)
{
    close(bind_socket(dir + "/" + name, false));
    const int fd = open((dir + "/" + name + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    if (held)
        CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);
    return fd;
}

void test_wayland(const std::string& dir)
{
    const int dead = make_display(dir, "urdp-100", false);
    const int dead2 = make_display(dir, "urdp-101-1", false);
    const int live = make_display(dir, "urdp-102", true);
    const int other = make_display(dir, "wayland-0", false);
    touch(dir + "/urdp-notes");  // no lock: not a display, left alone
    close(dead);
    close(dead2);
    close(other);

    CHECK(!remove_locked_socket(dir, "urdp-102"));  // in use
    CHECK(exists(dir + "/urdp-102") && exists(dir + "/urdp-102.lock"));

    CHECK_EQ(remove_stale_locked_sockets(dir, "urdp-"), size_t{2});
    CHECK(!exists(dir + "/urdp-100") && !exists(dir + "/urdp-100.lock"));
    CHECK(!exists(dir + "/urdp-101-1") && !exists(dir + "/urdp-101-1.lock"));
    CHECK(exists(dir + "/urdp-102") && exists(dir + "/urdp-102.lock"));
    CHECK(exists(dir + "/wayland-0") && exists(dir + "/urdp-notes"));
    // the lock was not taken over by the check: still held, still kept
    CHECK_EQ(remove_stale_locked_sockets(dir, "urdp-"), size_t{0});

    // the compositor stopped: now it goes
    close(live);
    CHECK(remove_locked_socket(dir, "urdp-102"));
    CHECK(!exists(dir + "/urdp-102") && !exists(dir + "/urdp-102.lock"));
    CHECK(remove_locked_socket(dir, "urdp-gone"));  // nothing there: fine
    unlink((dir + "/wayland-0").c_str());
    unlink((dir + "/wayland-0.lock").c_str());
    unlink((dir + "/urdp-notes").c_str());
}

void test_bus(const std::string& dir)
{
    const std::string live = dir + "/dbus-live";
    const std::string dead = dir + "/dbus-dead";
    const int l = bind_socket(live, true);
    close(bind_socket(dead, false));
    CHECK(unix_socket_listening(live));
    CHECK(!unix_socket_listening(dead));
    CHECK(!remove_bus_socket("unix:path=" + live + ",guid=0123"));
    CHECK(exists(live));
    CHECK(remove_bus_socket("unix:path=" + dead + ",guid=0123"));
    CHECK(!exists(dead));
    CHECK(remove_bus_socket("unix:abstract=/tmp/dbus-x,guid=1"));  // nothing on disk
    close(l);
    CHECK(remove_bus_socket("unix:path=" + live));  // no guid part either
    CHECK(!exists(live));
}

}  // namespace

int main()
{
    char tmpl[] = "/tmp/urdp-test-runtime-XXXXXX";
    const char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (!dir)
        return test_result();
    test_wayland(dir);
    test_bus(dir);
    CHECK(rmdir(dir) == 0);  // empty now: each test removed what it made
    return test_result();
}
