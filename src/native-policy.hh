#pragma once
#include "native-desktop.hh"
#include <map>
#include <set>

namespace desk
{
// Flatpak still merges the manifest, system policy and user overrides. Only
// remove defaults we would otherwise force above the user's choice via argv.
// Read at activation, not index time: Flatseal edits apply on the next run.
struct UserOverrides {
    std::set<string> environment;
    std::map<string, bool> sockets, devices;
    std::map<string, string> files;
    std::set<string> bus;
    bool reset_files = false;
    static Args values(const Key &file, const char *name)
    {
        if (!g_key_file_has_key(file.get(), "Context", name, nullptr))
            return {};
        gsize count = 0;
        GError *error = nullptr;
        std::unique_ptr<char *, decltype(&g_strfreev)> list(
            g_key_file_get_string_list(file.get(), "Context", name, &count, &error), g_strfreev);
        success(error);
        if (!count)
            return {};
        return {list.get(), list.get() + count};
    }
    void read(const fs::path &path)
    {
        if (!fs::exists(path))
            return;
        check(fs::is_regular_file(path) && fs::file_size(path) <= 4 * 1024 * 1024, "Invalid user override file");
        auto file = keyfile(path);
        for (auto group : {"Environment", "Session Bus Policy"}) {
            std::unique_ptr<char *, decltype(&g_strfreev)> keys(
                g_key_file_get_keys(file.get(), group, nullptr, nullptr), g_strfreev);
            for (char **p = keys.get(); p && *p; ++p) {
                if (string(group) == "Environment")
                    environment.insert(*p);
                else
                    bus.insert(*p);
            }
        }
        for (auto &name : values(file, "unset-environment"))
            environment.insert(name);
        auto permissions = [&](const char *name, std::map<string, bool> &dest) {
            for (auto &v : values(file, name))
                if (!v.empty())
                    dest[v.substr(v[0] == '!')] = v[0] != '!';
        };
        permissions("sockets", sockets);
        permissions("devices", devices);
        auto paths = values(file, "filesystems");
        if (std::find(paths.begin(), paths.end(), "!host:reset") != paths.end()) {
            reset_files = true;
            files.clear();
        }
        for (auto &value : paths) {
            if (value.empty())
                continue;
            auto path = value.substr(value[0] == '!');
            auto colon = path.find(':');
            if (colon != string::npos)
                path.resize(colon);
            if (!path.empty())
                files[path] = value;
        }
    }
    UserOverrides(const fs::path &installation, const string &app)
    {
        read(installation / "overrides/global");
        read(installation / "overrides" / app);
    }
    bool bus_override(const string &name) const
    {
        if (bus.count(name))
            return true;
        for (auto i = name.find('.'); i != string::npos; i = name.find('.', i + 1))
            if (bus.count(name.substr(0, i) + ".*"))
                return true;
        return false;
    }
    bool denied(const std::map<string, bool> &table, const string &key) const
    {
        auto it = table.find(key);
        return it != table.end() && !it->second;
    }
    bool controls_path(const string &path) const
    {
        if (reset_files)
            return true;
        for (auto &[name, value] : files)
            if (name[0] == '/' && within(fs::path(path).lexically_normal(), fs::path(name).lexically_normal()) &&
                (value[0] == '!' || name == path || value == name + ":ro"))
                return true;
        return false;
    }
    bool skip(const string &arg) const
    {
        if (arg.rfind("--env=", 0) == 0)
            return environment.count(arg.substr(6, arg.find('=', 6) - 6));
        if (arg.rfind("--socket=", 0) == 0)
            return sockets.count(arg.substr(9));
        if (arg.rfind("--talk-name=", 0) == 0)
            return bus_override(arg.substr(12));
        if (arg.rfind("--filesystem=", 0) == 0)
            return controls_path(arg.substr(13, arg.find(':', 13) - 13));
        return false;
    }
    bool gpu_allowed() const
    {
        if (denied(devices, "dri") || denied(devices, "all") || denied(sockets, "x11") ||
            controls_path("/work/gpu"))
            return false;
        for (auto name : {"LD_LIBRARY_PATH", "LIBGL_ALWAYS_SOFTWARE", "EGL_PLATFORM", "LIBGL_DRIVERS_PATH",
                          "MESA_LOADER_DRIVER_OVERRIDE", "__GLX_VENDOR_LIBRARY_NAME",
                          "__EGL_VENDOR_LIBRARY_FILENAMES", "VK_DRIVER_FILES", "GALLIUM_DRIVER",
                          "VTEST_SOCKET_NAME", "GSK_RENDERER", "FLATPAK_GL_DRIVERS"})
            if (environment.count(name))
                return false;
        return true;
    }
    // A few compatibility profiles clear the entire inherited filesystem
    // list. Only replay explicit choices within the Linux sharing directory,
    // including narrower denials. Never reopen host, app data or broker paths.
    void restore_shared(Args &cmd, const fs::path &shared) const
    {
        for (auto &[name, value] : files) {
            fs::path path(name);
            if (!path.is_absolute() || path.lexically_normal() != path || !within(path, shared))
                continue;
            if (value[0] == '!') {
                cmd.push_back("--nofilesystem=" + name);
            } else if (value == name || value == name + ":ro" || value == name + ":rw" ||
                       value == name + ":create") {
                check(within(fs::weakly_canonical(path), fs::weakly_canonical(shared)),
                      "Shared override leaves Linux files");
                cmd.push_back("--filesystem=" + value);
            }
        }
    }
};

struct LaunchMode {
    bool gpu, chromium, virgl = false;
};
inline LaunchMode desktop_policy(const fs::path &work, const fs::path &profile, const string &app, Args &cmd)
{
    if (cmd.size() < 3 || cmd[0] != "/usr/bin/flatpak" || cmd[1] != "run")
        return {false, false};
    auto id = std::find(cmd.begin() + 2, cmd.end(), app);
    check(id != cmd.end(), "Missing application ID");
    auto installation = profile / "flatpak";
    UserOverrides policy(installation, app);
    auto metadata = installation / "app" / app / "current/active/metadata";
    string runtime, base, command;
    if (fs::is_regular_file(metadata)) {
        auto file = keyfile(metadata);
        auto field = [&](const char *key) {
            return take(g_key_file_get_string(file.get(), "Application", key, nullptr));
        };
        runtime = field("runtime");
        base = field("base");
        command = field("command");
    }
    bool kde = runtime.rfind("org.kde.Platform/", 0) == 0 || app == "org.kde.kate";
    bool browser = app == "org.chromium.Chromium" || (base.rfind("app/org.chromium.Chromium.BaseApp/", 0) == 0 &&
                                                      (command == "chromium" || command == "chromium-browser"));
    Args args, tail(id + 1, cmd.end());
    for (auto p = cmd.begin(); p != id; ++p)
        if (!policy.skip(*p))
            args.push_back(*p);
    auto add = [&](const string &arg) {
        if (std::find(args.begin(), args.end(), arg) == args.end())
            args.push_back(arg);
    };
    if (policy.denied(policy.sockets, "x11"))
        add("--nosocket=fallback-x11");
    if (policy.controls_path(work / "glycin-compat"))
        args.erase(std::remove(args.begin(), args.end(),
                               "--env=LD_PRELOAD=" + (work / "glycin-compat/glycin-compat.so").string()),
                   args.end());
    if (kde && fs::is_regular_file(work / "qt-tmpfile-compat.so") && !policy.environment.count("LD_PRELOAD") &&
        !policy.controls_path(work / "qt-tmpfile-compat.so")) {
        auto lib = (work / "qt-tmpfile-compat.so").string();
        add("--filesystem=" + lib + ":ro");
        auto it =
            std::find_if(args.begin(), args.end(), [](auto &a) { return a.rfind("--env=LD_PRELOAD=", 0) == 0; });
        if (it == args.end())
            args.push_back("--env=LD_PRELOAD=" + lib);
        else
            *it += ":" + lib;
    }
    if (browser || app == "org.kde.kate") {
        add("--nosocket=cups");
        add("--nofilesystem=host:reset");
    }
    auto entry =
        std::find_if(args.begin(), args.end(), [](const string &s) { return s.rfind("--command=", 0) == 0; });
    auto primary = entry == args.end() || *entry == "--command=" + command;
    if (browser) {
        add("--nosocket=pcsc");
        add("--nosocket=ssh-auth");
        add("--nodevice=all");
    }
    if (browser && primary) {
        tail.insert(tail.begin(),
                    {"--disable-gpu", "--ozone-platform=x11", "--no-first-run", "--no-default-browser-check"});
    }
    if (std::find(args.begin(), args.end(), "--nofilesystem=host:reset") != args.end())
        policy.restore_shared(args, work / "linux-files");
    args.push_back(app);
    args.insert(args.end(), tail.begin(), tail.end());
    cmd.swap(args);
    const auto channel = work / "run/virgl";
    const bool virgl = !policy.controls_path(channel) && !policy.controls_path(channel / "probe") &&
                       !policy.controls_path(channel / "vtest");
    return {policy.gpu_allowed(), (browser && primary) || app == "com.visualstudio.code", virgl};
}
} // namespace desk
