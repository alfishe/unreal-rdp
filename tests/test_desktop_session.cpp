// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/desktop_session.h"

#include <algorithm>

#include "check.h"

using namespace urdp;

namespace {

void test_ubuntu()
{
    // as shipped by Ubuntu 24.04
    const char* text =
        "[Desktop Entry]\n"
        "Name=Ubuntu\n"
        "Comment=This session logs you into Ubuntu\n"
        "Exec=env GNOME_SHELL_SESSION_MODE=ubuntu /usr/bin/gnome-session --session=ubuntu\n"
        "TryExec=/usr/bin/gnome-shell\n"
        "Type=Application\n"
        "DesktopNames=ubuntu;GNOME;\n"
        "X-GDM-SessionRegisters=true\n";
    const auto d = parse_session_file("ubuntu", text);
    CHECK(d.has_value());
    CHECK(d->name == "ubuntu");
    CHECK(d->current_desktop == "ubuntu:GNOME");
    CHECK(d->shell_mode == "ubuntu");
}

void test_plain_gnome()
{
    const auto d = parse_session_file("gnome", "[Desktop Entry]\r\nName=GNOME\r\nExec=gnome-session\r\n"
                                               "DesktopNames=GNOME\r\n");
    CHECK(d.has_value());
    CHECK(d->current_desktop == "GNOME");
    CHECK(d->shell_mode.empty());
}

void test_other_groups_and_odd_lines()
{
    const char* text =
        "# comment\n"
        "DesktopNames=outside\n"
        "[Desktop Action x]\n"
        "DesktopNames=action\n"
        "Exec=env GNOME_SHELL_SESSION_MODE=wrong x\n"
        "[Desktop Entry]\n"
        "no equals sign here\n"
        "  DesktopNames = a ; ;b;  \n"
        "Exec=env   GNOME_SHELL_SESSION_MODE=m   gnome-session\n";
    const auto d = parse_session_file("x", text);
    CHECK(d.has_value());
    CHECK(d->current_desktop == "a:b");
    CHECK(d->shell_mode == "m");
}

void test_not_a_session()
{
    CHECK(!parse_session_file("x", "").has_value());
    CHECK(!parse_session_file("x", "DesktopNames=GNOME\n").has_value());
    CHECK(!parse_session_file("x", "[Desktop Entry]\nHidden=true\nDesktopNames=GNOME\n").has_value());
    // an entry without names is still a session; the shell runs plain
    const auto d = parse_session_file("x", "[Desktop Entry]\nExec=foo\n");
    CHECK(d.has_value() && d->current_desktop.empty() && d->shell_mode.empty());
}

void test_pick()
{
    CHECK(pick_session("ubuntu", {"ubuntu-wayland", "ubuntu"}) == "ubuntu");
    CHECK(pick_session("ubuntu-wayland", {"ubuntu", "ubuntu-wayland"}) == "ubuntu-wayland");
    CHECK(pick_session("plasma", {"ubuntu-wayland", "ubuntu"}) == "ubuntu");  // not installed
    CHECK(pick_session("", {"zz", "gnome"}) == "gnome");
    CHECK(pick_session("gnome", {}).empty());
}

bool has(const std::vector<std::string>& v, const std::string& e)
{
    return std::find(v.begin(), v.end(), e) != v.end();
}

int count(const std::vector<std::string>& v, const std::string& prefix)
{
    return static_cast<int>(std::count_if(v.begin(), v.end(), [&](const auto& e) { return e.starts_with(prefix); }));
}

std::string activation(const SessionEnvironment& env, const std::string& name)
{
    for (const auto& [n, v] : env.activation)
        if (n == name)
            return v;
    return "<unset>";
}

void test_environment()
{
    const std::vector<std::string> server = {
        "HOME=/home/u", "PATH=/usr/bin", "DISPLAY=:10.0", "WAYLAND_DISPLAY=wayland-0",
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1/bus", "XDG_SESSION_TYPE=tty",
        "XDG_CURRENT_DESKTOP=KDE", "LANG=C.UTF-8", "DISPLAYS_NOT_A_DISPLAY=1"};
    const DesktopSession ubuntu{"ubuntu", "ubuntu:GNOME", "ubuntu"};
    const auto env = session_environment(server, ubuntu, "urdp-7");

    // the server's own session must not leak into the new one
    CHECK(count(env.shell, "DISPLAY=") == 0);
    CHECK(count(env.shell, "WAYLAND_DISPLAY=") == 0);  // the shell gets --wayland-display
    CHECK(count(env.shell, "DBUS_SESSION_BUS_ADDRESS=") == 0);
    CHECK(has(env.shell, "XDG_SESSION_TYPE=wayland") && count(env.shell, "XDG_SESSION_TYPE=") == 1);
    CHECK(has(env.shell, "XDG_CURRENT_DESKTOP=ubuntu:GNOME") && count(env.shell, "XDG_CURRENT_DESKTOP=") == 1);
    CHECK(has(env.shell, "GNOME_SHELL_SESSION_MODE=ubuntu"));
    CHECK(has(env.shell, "DESKTOP_SESSION=ubuntu") && has(env.shell, "XDG_SESSION_DESKTOP=ubuntu"));
    // the rest is kept, also names that only start like a dropped one
    CHECK(has(env.shell, "PATH=/usr/bin") && has(env.shell, "LANG=C.UTF-8") && has(env.shell, "DISPLAYS_NOT_A_DISPLAY=1"));
    CHECK(has(env.shell, "CLUTTER_PAINT=disable-clipped-redraws"));

    CHECK(activation(env, "WAYLAND_DISPLAY") == "urdp-7");
    CHECK(activation(env, "XDG_CURRENT_DESKTOP") == "ubuntu:GNOME");
    CHECK(activation(env, "GDK_BACKEND") == "wayland");

    // own browser profiles, for the shell's children and activated services
    CHECK(has(env.shell, "CHROME_CONFIG_HOME=/home/u/.local/state/unreal-rdp/headless"));
    CHECK(activation(env, "CHROME_CONFIG_HOME") == "/home/u/.local/state/unreal-rdp/headless");
}

void test_environment_overrides()
{
    // XDG_STATE_HOME is used when absolute; the caller's CHROME_CONFIG_HOME,
    // CLUTTER_PAINT and (without a desktop session) desktop names stay
    auto env = session_environment({"HOME=/h", "XDG_STATE_HOME=/s", "XDG_CURRENT_DESKTOP=X"}, std::nullopt, "d");
    CHECK(has(env.shell, "CHROME_CONFIG_HOME=/s/unreal-rdp/headless"));
    CHECK(has(env.shell, "XDG_CURRENT_DESKTOP=X"));
    CHECK(activation(env, "XDG_CURRENT_DESKTOP") == "<unset>");
    CHECK(count(env.shell, "GNOME_SHELL_SESSION_MODE=") == 0);

    env = session_environment({"HOME=/h", "XDG_STATE_HOME=relative"}, std::nullopt, "d");
    CHECK(has(env.shell, "CHROME_CONFIG_HOME=/h/.local/state/unreal-rdp/headless"));

    env = session_environment({"HOME=/h", "CHROME_CONFIG_HOME=/mine", "CLUTTER_PAINT=x"}, std::nullopt, "d");
    CHECK(has(env.shell, "CHROME_CONFIG_HOME=/mine") && count(env.shell, "CHROME_CONFIG_HOME=") == 1);
    CHECK(activation(env, "CHROME_CONFIG_HOME") == "/mine");
    CHECK(has(env.shell, "CLUTTER_PAINT=x") && count(env.shell, "CLUTTER_PAINT=") == 1);
    CHECK(activation(env, "PULSE_SINK") == "<unset>");  // no sound output: nothing set

    // the server's sound output: the shell's children and activated
    // services play to it
    env = session_environment({"HOME=/h", "PULSE_SINK=unreal-rdp-42"}, std::nullopt, "d");
    CHECK(has(env.shell, "PULSE_SINK=unreal-rdp-42") && count(env.shell, "PULSE_SINK=") == 1);
    CHECK(activation(env, "PULSE_SINK") == "unreal-rdp-42");

    // the profile named by the server (its port): servers side by side do
    // not share one (Chrome would open its window in the other's desktop)
    env = session_environment({"HOME=/h"}, std::nullopt, "d", "headless-3393");
    CHECK(has(env.shell, "CHROME_CONFIG_HOME=/h/.local/state/unreal-rdp/headless-3393"));
    CHECK(activation(env, "CHROME_CONFIG_HOME") == "/h/.local/state/unreal-rdp/headless-3393");
    // the server's own CHROME_CONFIG_HOME still wins
    env = session_environment({"HOME=/h", "CHROME_CONFIG_HOME=/mine"}, std::nullopt, "d", "headless-3393");
    CHECK(activation(env, "CHROME_CONFIG_HOME") == "/mine");
}

void test_environment_locales()
{
    // locales the system does not have are left out (ssh passes a Mac's
    // LC_CTYPE=UTF-8; gnome-terminal-server exits on it), the rest stays
    const auto env = session_environment({"HOME=/h", "LANG=C.UTF-8", "LC_CTYPE=UTF-8", "LC_TIME=xx_NOWHERE.UTF-8",
                                          "LC_NUMERIC=POSIX", "LC_ALL=", "LANGUAGE=en:xx", "LC_X_NOT_LOCALE"},
                                         std::nullopt, "d");
    CHECK(has(env.shell, "LANG=C.UTF-8"));
    CHECK(has(env.shell, "LC_NUMERIC=POSIX"));
    CHECK(has(env.shell, "LC_ALL="));
    CHECK(has(env.shell, "LANGUAGE=en:xx"));
    CHECK(has(env.shell, "LC_X_NOT_LOCALE"));
    CHECK(count(env.shell, "LC_CTYPE=") == 0);
    CHECK(count(env.shell, "LC_TIME=") == 0);
    CHECK_EQ(env.dropped_locales.size(), size_t(2));
}

}  // namespace

int main()
{
    test_ubuntu();
    test_plain_gnome();
    test_other_groups_and_odd_lines();
    test_not_a_session();
    test_pick();
    test_environment();
    test_environment_overrides();
    test_environment_locales();
    return test_result();
}
