// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/runtime_files.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>

namespace urdp {

namespace {

constexpr const char* kLock = ".lock";

bool ends_with(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// Nobody holds the lock file (or there is none).
bool lock_free(const std::string& lock)
{
    const int fd = open(lock.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT;
    const bool free = flock(fd, LOCK_EX | LOCK_NB) == 0;
    close(fd);  // drops the lock if taken
    return free;
}

}  // namespace

bool unix_socket_listening(const std::string& path)
{
    sockaddr_un a{};
    if (path.size() >= sizeof(a.sun_path))
        return false;
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    const bool ok = connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
    close(fd);
    return ok;
}

bool remove_locked_socket(const std::string& dir, const std::string& name)
{
    const std::string path = dir + "/" + name;
    const std::string lock = path + kLock;
    if (!lock_free(lock))
        return false;
    unlink(path.c_str());
    unlink(lock.c_str());
    return true;
}

size_t remove_stale_locked_sockets(const std::string& dir, const std::string& prefix)
{
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (const dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.compare(0, prefix.size(), prefix) == 0 && ends_with(n, kLock))
                names.push_back(n.substr(0, n.size() - std::strlen(kLock)));
        }
        closedir(d);
    }
    size_t removed = 0;
    for (const auto& n : names)
        removed += remove_locked_socket(dir, n) ? 1 : 0;
    return removed;
}

bool remove_bus_socket(const std::string& address)
{
    const std::string key = "unix:path=";
    if (address.compare(0, key.size(), key) != 0)
        return true;
    const std::string path = address.substr(key.size(), address.find(',') - key.size());
    if (path.empty() || unix_socket_listening(path))
        return false;
    unlink(path.c_str());
    return true;
}

}  // namespace urdp
