#pragma once
#include "native-desktop.hh"
#include "native-policy.hh"

namespace desk
{
// A supported graphics library on the outer desktop says nothing about the
// app runtime's Mesa ABI. Each candidate must pass an X11/EGL readback there.
struct Graphics {
    Args command;
    bool virgl = false;
};

inline Graphics select_graphics(const fs::path &work, const string &app, const Args &cmd, LaunchMode mode)
{
    const auto id = std::find(cmd.begin(), cmd.end(), app);
    check(id != cmd.end(), "Missing app ID");
    if (!mode.gpu || (mode.chromium && std::count(id, cmd.end(), "--disable-gpu") > 1))
        return {};
    bool attempted = false;
    for (bool virgl : {false, true}) {
        if (virgl && !mode.virgl)
            continue;
        const auto dir = work / (virgl ? "run/virgl" : "gpu");
        const auto overlay = dir.string();
        std::error_code ec;
        if (!fs::is_regular_file(dir / "probe", ec))
            continue;
        attempted = true;
        Args fast;
        string libs;
        for (auto it = cmd.begin(); it != id; ++it) {
            if (!virgl && it->rfind("--env=LD_LIBRARY_PATH=", 0) == 0) {
                libs = ":" + it->substr(strlen("--env=LD_LIBRARY_PATH="));
                continue;
            }
            if (*it != "--env=LIBGL_ALWAYS_SOFTWARE=1")
                fast.push_back(*it == "--env=GSK_RENDERER=cairo" ? "--env=GSK_RENDERER=gl" : *it);
        }
        Args flags = {"--filesystem=" + overlay + ":ro", "--env=EGL_PLATFORM=x11"};
        if (virgl) {
            // Mesa's swrast frontend loads the virpipe Gallium client. Only
            // accept a VirGL context; ordinary llvmpipe is a failed probe.
            flags.insert(flags.end(), {"--env=LIBGL_ALWAYS_SOFTWARE=1", "--env=GALLIUM_DRIVER=virpipe",
                                       "--env=VTEST_SOCKET_NAME=" + overlay + "/vtest"});
        } else {
            flags.insert(flags.end(), {"--env=LD_LIBRARY_PATH=" + overlay + "/lib" + libs,
                                       "--env=LIBGL_ALWAYS_SOFTWARE=0", "--env=MESA_LOADER_DRIVER_OVERRIDE=kgsl",
                                       "--env=LIBGL_DRIVERS_PATH=" + overlay + "/lib/dri",
                                       "--env=__GLX_VENDOR_LIBRARY_NAME=mesa",
                                       "--env=__EGL_VENDOR_LIBRARY_FILENAMES=" + overlay + "/egl.json",
                                       "--env=VK_DRIVER_FILES=" + overlay + "/vulkan.json"});
        }
        Args probe = {"/usr/bin/timeout",
                      "-k",
                      "1",
                      "12",
                      "/usr/bin/flatpak",
                      "run",
                      "--user",
                      "--sandbox",
                      "--socket=x11",
                      "--no-session-bus",
                      "--no-a11y-bus",
                      "--no-documents-portal"};
        probe.insert(probe.end(), flags.begin(), flags.end());
        probe.push_back("--command=" + overlay + "/probe");
        probe.push_back(app);
        std::vector<char *> av;
        for (auto &word : probe)
            av.push_back(word.data());
        av.push_back(nullptr);
        char *out = nullptr;
        int rc = 0;
        bool ok = g_spawn_sync(nullptr, av.data(), nullptr, G_SPAWN_STDERR_TO_DEV_NULL, nullptr, nullptr, &out,
                               nullptr, &rc, nullptr);
        auto result = take(out);
        const char *backend = virgl ? "virgl" : "kgsl";
        if (!ok || rc || result.rfind(virgl ? "virgl_renderer=" : "hardware_renderer=", 0) != 0) {
            g_printerr("FlatpakGraphics app=%s candidate=%s reason=runtime-probe status=%d\n", app.c_str(),
                       backend, rc);
            continue;
        }
        g_printerr("FlatpakGraphics app=%s backend=%s %s\n", app.c_str(), backend, result.c_str());
        fast.insert(fast.end(), flags.begin(), flags.end());
        fast.push_back(app);
        Args tail(id + 1, cmd.end());
        auto disable = std::find(tail.begin(), tail.end(), "--disable-gpu");
        if (mode.chromium && disable != tail.end()) {
            tail.erase(disable);
            fast.push_back("--use-gl=angle");
            fast.push_back("--use-angle=gles-egl");
        }
        fast.insert(fast.end(), tail.begin(), tail.end());
        return {std::move(fast), virgl};
    }
    if (attempted)
        g_printerr("FlatpakGraphics app=%s backend=software reason=runtime-probe\n", app.c_str());
    return {};
}
} // namespace desk
