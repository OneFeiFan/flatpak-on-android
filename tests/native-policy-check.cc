#include "../src/native-policy.hh"
#include <iostream>

namespace
{
using namespace desk;
struct PrivateRoot {
    fs::path dir;
    PrivateRoot()
    {
        string pattern = "/tmp/fpc-policy-XXXXXX";
        check(g_mkdtemp(pattern.data()), "private directory");
        dir = pattern;
    }
    ~PrivateRoot()
    {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};
bool has(const Args &args, const string &arg) { return std::find(args.begin(), args.end(), arg) != args.end(); }
void overrides(Args options)
{
    options.insert(options.begin(), {"/usr/bin/flatpak", "override", "--user"});
    std::vector<char *> argv;
    for (auto &arg : options)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    int status = -1;
    GError *error = nullptr;
    g_spawn_sync(nullptr, argv.data(), nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, nullptr, &status,
                 &error);
    success(error);
    check(status == 0, "flatpak override failed");
}
} // namespace
int main()
try {
    using namespace desk;
    PrivateRoot tmp;
    auto work = tmp.dir, profile = work / "installed", installation = profile / "flatpak";
    auto shared = work / "linux-files", child = shared / "folder with spaces";
    fs::create_directories(installation);
    fs::create_directories(child);
    for (auto &key : {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "FLATPAK_USER_DIR"})
        check(!setenv(key, (string(key) == "FLATPAK_USER_DIR" ? installation : profile).c_str(), 1),
              "environment");
    const string app = "org.example.Editor", audio = "--socket=pulseaudio", render = "--env=GSK_RENDERER=cairo";
    const string bus = "--talk-name=org.freedesktop.portal.Desktop", share = "--filesystem=" + shared.string();
    const string locked = "--no-talk-name=org.freedesktop.impl.portal.PermissionStore";
    const string preload = "--env=LD_PRELOAD=" + (work / "glycin-compat/glycin-compat.so").string();
    auto make = [&](string id) {
        return Args{"/usr/bin/flatpak",
                    "run",
                    "--user",
                    "--socket=x11",
                    audio,
                    bus,
                    locked,
                    render,
                    "--env=GTK_USE_PORTAL=1",
                    share,
                    preload,
                    id,
                    "--socket=x11",
                    "name with spaces"};
    };
    auto original = make(app), args = original;
    auto mode = desktop_policy(work, profile, app, args);
    check(args == original && mode.gpu, "unexpected change to ordinary app");
    overrides({"--nosocket=pulseaudio", "--no-talk-name=org.freedesktop.portal.Desktop",
               "--nofilesystem=" + shared.string(), "--unset-env=GTK_USE_PORTAL"});
    overrides({"--nosocket=x11", "--nodevice=dri", "--env=GSK_RENDERER=gl", app});
    args = original;
    mode = desktop_policy(work, profile, app, args);
    check(!mode.gpu && !has(args, audio) && !has(args, bus) && !has(args, render) && !has(args, share) &&
              !has(args, "--env=GTK_USE_PORTAL=1") && has(args, locked) && has(args, "--nosocket=fallback-x11") &&
              std::count(args.begin(), args.end(), "--socket=x11") == 1 && args.back() == "name with spaces",
          "override suppression or payload changed");
    overrides({"--reset", app});
    args = original;
    check(desktop_policy(work, profile, app, args).gpu && has(args, render) && !has(args, audio),
          "app reset did not preserve global settings");
    auto metadata = installation / "app" / app / "current/active/metadata";
    save(metadata, "[Application]\nruntime=org.kde.Platform/aarch64/6.8\n");
    save(work / "qt-tmpfile-compat.so", "test");
    args = original;
    desktop_policy(work, profile, app, args);
    check(has(args, preload + ":" + (work / "qt-tmpfile-compat.so").string()), "KDE preload chain");
    overrides({"--env=LD_PRELOAD=/app/override.so", app});
    args = original;
    desktop_policy(work, profile, app, args);
    check(std::none_of(args.begin(), args.end(), [](auto &v) { return v.rfind("--env=LD_PRELOAD=", 0) == 0; }),
          "explicit preload overwritten");
    save(metadata, "[Application]\nbase=app/org.chromium.Chromium.BaseApp/x86_64/24.08\ncommand=chromium\n");
    auto grant = "--filesystem=" + child.string() + ":ro";
    overrides({grant, "--filesystem=/work/broker", app});
    args = original;
    mode = desktop_policy(work, profile, app, args);
    check(mode.chromium && has(args, "--ozone-platform=x11") && has(args, "--nofilesystem=host:reset") &&
              has(args, grant) && !has(args, share) && !has(args, "--filesystem=/work/broker"),
          "shared override replay");
    overrides({"--nofilesystem=" + child.string(), app});
    args = original;
    args.insert(args.begin() + 2, "--command=other");
    mode = desktop_policy(work, profile, app, args);
    check(!mode.chromium && !has(args, "--ozone-platform=x11") && !has(args, grant) &&
              has(args, "--nofilesystem=" + child.string()),
          "secondary command or revoked file");
    fs::create_directory_symlink(profile, shared / "escape");
    overrides({"--filesystem=" + (shared / "escape").string() + ":ro", app});
    args = original;
    bool refused = false;
    try {
        desktop_policy(work, profile, app, args);
    } catch (const std::runtime_error &) {
        refused = true;
    }
    check(refused, "symlink escaped shared root");
    std::cout << "policy: global, per-app, reset, argv, KDE, Chromium, shared-ro, revoke, symlink passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
