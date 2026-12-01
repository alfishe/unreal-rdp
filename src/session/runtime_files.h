// SPDX-License-Identifier: GPL-3.0-or-later
// The sockets a session leaves in the file system. mutter keeps its Wayland
// socket ($XDG_RUNTIME_DIR/NAME with NAME.lock) and dbus-daemon its bus
// socket (/tmp/dbus-*) after it stops, even on SIGTERM; a killed PipeWire
// daemon keeps its sockets too. A server that starts a session per run would
// leave them every run.
//
// A socket with a lock file (Wayland, PipeWire) is stale when nobody holds the
// lock (flock), the test libwayland itself makes before it takes a name over.
// A socket without one is stale when nobody accepts connections on it.
#pragma once

#include <cstddef>
#include <string>

namespace urdp {

// Someone accepts connections on the Unix socket at `path`.
bool unix_socket_listening(const std::string& path);

// Removes the socket `name` in `dir` and its lock file, unless the lock is
// held (its server still runs). True if removed or not there.
bool remove_locked_socket(const std::string& dir, const std::string& name);

// Removes the stale locked sockets in `dir` whose names start with `prefix`
// (what earlier runs left: a crash, a kill). Returns how many.
size_t remove_stale_locked_sockets(const std::string& dir, const std::string& prefix);

// Removes the socket file of a D-Bus address ("unix:path=/tmp/dbus-x,guid=..."),
// unless a bus still listens on it. Abstract and other addresses: nothing to do.
bool remove_bus_socket(const std::string& address);

}  // namespace urdp
