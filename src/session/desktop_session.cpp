// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/desktop_session.h"

#include <locale.h>

#include <algorithm>

namespace urdp {

namespace {

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split(std::string_view s, char sep)
{
    std::vector<std::string_view> out;
    while (true) {
        const size_t p = s.find(sep);
        out.push_back(s.substr(0, p));
        if (p == std::string_view::npos)
            return out;
        s.remove_prefix(p + 1);
    }
}

}  // namespace

std::optional<DesktopSession> parse_session_file(std::string_view name, std::string_view text)
{
    DesktopSession d;
    d.name = std::string(name);
    bool in_entry = false;
    bool seen_entry = false;
    for (std::string_view line : split(text, '\n')) {
        line = trim(line);
        if (line.empty() || line.front() == '#')
            continue;
        if (line.front() == '[') {
            in_entry = line == "[Desktop Entry]";
            seen_entry = seen_entry || in_entry;
            continue;
        }
        if (!in_entry)
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos)
            continue;
        const std::string_view key = trim(line.substr(0, eq));
        const std::string_view value = trim(line.substr(eq + 1));
        if (key == "Hidden" && value == "true")
            return std::nullopt;
        if (key == "DesktopNames") {
            d.current_desktop.clear();
            for (std::string_view n : split(value, ';')) {
                n = trim(n);
                if (n.empty())
                    continue;
                if (!d.current_desktop.empty())
                    d.current_desktop += ':';
                d.current_desktop += n;
            }
        } else if (key == "Exec") {
            // "env GNOME_SHELL_SESSION_MODE=ubuntu /usr/bin/gnome-session ..."
            constexpr std::string_view kMode = "GNOME_SHELL_SESSION_MODE=";
            for (std::string_view tok : split(value, ' ')) {
                if (tok.starts_with(kMode))
                    d.shell_mode = std::string(tok.substr(kMode.size()));
            }
        }
    }
    if (!seen_entry)
        return std::nullopt;
    return d;
}

namespace {

// LANG and LC_* name locales (LANGUAGE is a list of languages, not one)
bool is_locale_variable(std::string_view name)
{
    return name == "LANG" || name.starts_with("LC_");
}

bool locale_exists(const std::string& value)
{
    if (value.empty())
        return true;  // unset in effect
    locale_t l = newlocale(LC_ALL_MASK, value.c_str(), static_cast<locale_t>(nullptr));
    if (!l)
        return false;
    freelocale(l);
    return true;
}

}  // namespace

SessionEnvironment session_environment(const std::vector<std::string>& inherited,
                                       const std::optional<DesktopSession>& session,
                                       const std::string& wayland_display, const std::string& profile)
{
    auto value = [&](std::string_view name) -> std::optional<std::string> {
        for (const auto& e : inherited)
            if (e.size() > name.size() && e.starts_with(name) && e[name.size()] == '=')
                return e.substr(name.size() + 1);
        return std::nullopt;
    };
    // replaced by our own values, or meaningless in the new session
    std::vector<std::string_view> drop = {"DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS",
                                          "XDG_SESSION_TYPE"};
    if (session) {
        drop.insert(drop.end(), {"XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "DESKTOP_SESSION",
                                 "GNOME_SHELL_SESSION_MODE"});
    }

    SessionEnvironment env;
    for (const auto& e : inherited) {
        const size_t eq = e.find('=');
        const std::string_view name = std::string_view(e).substr(0, eq);
        if (std::find(drop.begin(), drop.end(), name) != drop.end())
            continue;
        if (is_locale_variable(name) && eq != std::string::npos && !locale_exists(e.substr(eq + 1))) {
            env.dropped_locales.push_back(e);
            continue;
        }
        env.shell.push_back(e);
    }
    auto set = [&](const std::string& name, const std::string& v, bool activation) {
        env.shell.push_back(name + "=" + v);
        if (activation)
            env.activation.emplace_back(name, v);
    };
    set("XDG_SESSION_TYPE", "wayland", true);
    env.activation.emplace_back("WAYLAND_DISPLAY", wayland_display);
    env.activation.emplace_back("GDK_BACKEND", "wayland");
    if (session) {
        set("DESKTOP_SESSION", session->name, true);
        set("XDG_SESSION_DESKTOP", session->name, true);
        if (!session->current_desktop.empty())
            set("XDG_CURRENT_DESKTOP", session->current_desktop, true);
        if (!session->shell_mode.empty())
            set("GNOME_SHELL_SESSION_MODE", session->shell_mode, false);
    }
    // The headless virtual monitor (mutter 46) misses the old position of an
    // animated cursor in its damage, so with clipped redraws every cursor
    // frame stays in the picture as a trail, whatever the screencast cursor
    // mode. We capture whole frames anyway; repainting all of it costs GPU
    // time only. tests/integration/cursor_trails.sh checks this.
    if (!value("CLUTTER_PAINT"))
        set("CLUTTER_PAINT", "disable-clipped-redraws", false);

    // the desktop's sound output (the server's own sink), for applications
    // the session bus starts too
    if (const auto sink = value("PULSE_SINK"))
        env.activation.emplace_back("PULSE_SINK", *sink);

    if (const auto own = value("CHROME_CONFIG_HOME")) {
        env.activation.emplace_back("CHROME_CONFIG_HOME", *own);
    } else {
        std::string state = value("XDG_STATE_HOME").value_or("");
        if (state.empty() || state.front() != '/')
            state = value("HOME").value_or("") + "/.local/state";
        set("CHROME_CONFIG_HOME", state + "/unreal-rdp/" + profile, true);
    }
    return env;
}

std::string pick_session(const std::string& wanted, std::vector<std::string> available)
{
    if (available.empty())
        return {};
    if (!wanted.empty() && std::find(available.begin(), available.end(), wanted) != available.end())
        return wanted;
    std::sort(available.begin(), available.end());
    return available.front();
}

}  // namespace urdp
