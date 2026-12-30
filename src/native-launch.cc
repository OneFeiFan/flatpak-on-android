#include "native-audio.hh"
#include "native-session.hh"
#include "native-install.hh"
#include "native-gpu-stage.hh"
#include <memory>
#include <poll.h>
#include <sys/un.h>
namespace launch
{
// Some bundled Termux:X11 loaders open this app-owned library at a fixed
// path. Android can reject it when the owner's write bit is set. Keep the
// original descriptor so even a concurrent package update cannot redirect
// the restoration to another file.
struct LoaderMode {
    int fd = -1;
    mode_t mode = 0;
    explicit LoaderMode(const Path &lib)
    {
        if (access(lib.c_str(), W_OK) != 0)
            return;
        fd = open(lib.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        check(fd >= 0, "Cannot open the Termux:X11 library");
        struct stat st {
        };
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1 ||
            (st.st_mode & 07022) || flock(fd, LOCK_EX | LOCK_NB)) {
            close(fd);
            fd = -1;
            throw std::runtime_error("Expected a private Termux:X11 library owned by the application");
        }
        mode = st.st_mode & 0777;
        if (fchmod(fd, mode & ~S_IWUSR)) {
            close(fd);
            fd = -1;
            throw std::runtime_error("Could not make the Termux:X11 library read-only");
        }
    }
    void restore()
    {
        if (fd < 0)
            return;
        struct stat st {
        };
        bool ok = !fstat(fd, &st) && (st.st_mode & 0777) == (mode & ~S_IWUSR) && !fchmod(fd, mode);
        close(fd);
        fd = -1;
        check(ok, "Could not restore the original Termux:X11 library mode");
    }
    ~LoaderMode()
    {
        try {
            restore();
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
        }
    }
};
struct Options {
    Path prefix = env("PREFIX", "/usr"), state, session, source,
         bin = fs::canonical("/proc/self/exe").parent_path(), pairing, documents, gpu, chroot_socket;
    Path virgl = env("VTEST_SOCKET_NAME"), usb_bridge, host_session_bus, host_system_bus;
    string backend = "proot", display = ":0", profile, flatseal, input_backend;
    bool doctor = false, audio = false, tools = false, cast = false, remote = false, prepared = false, software = false,
         glycin = false, private_overrides = false;
    Args dns, command;
    Options(int argc, char **argv)
    {
        for (int i = 1; i < argc; i++) {
            string a = argv[i], key = a.substr(0, a.find('=')), v;
            if (key != a) {
                v = a.substr(key.size() + 1);
                check(!v.empty(), "empty " + key);
            }
            if (a == "desktop" || a == "--installed")
                continue;
            if (a == "doctor" && i == 1)
                doctor = true;
            else if (a == "--prepared-chroot")
                prepared = true;
            else if (a == "--audio")
                audio = true;
            else if (a == "--linux-remote-clipboard" || a == "--linux-remote-desktop")
                remote = true;
            else if (a == "--linux-screencast")
                cast = true;
            else if (a == "--linux-portal-tools")
                tools = true;
            else if (a == "--private-overrides")
                private_overrides = true;
            else if (a == "--glycin-compat")
                glycin = true;
            else if (a == "--software-rendering")
                software = true;
            else if (a == "--linux-files" || a == "--linux-file-portal" || a == "--linux-notifications" ||
                     a == "--linux-desktop-portals" || a == "--linux-app-handlers" || a == "--linux-spawn")
                continue;
            else if (a == "--exec") {
                command = Args(argv + i + 1, argv + argc);
                check(!command.empty() && command[0].front() == '/', "absolute command required");
                break;
            } else if (v.empty())
                throw std::runtime_error("unsupported option " + key);
            else if (key == "--state")
                state = v;
            else if (key == "--session")
                session = v;
            else if (key == "--profiles-from")
                source = v;
            else if (key == "--android-media")
                pairing = v;
            else if (key == "--gpu-bundle")
                gpu = v;
            else if (key == "--virgl-socket")
                virgl = v;
            else if (key == "--usb-bridge")
                usb_bridge = v;
            else if (key == "--host-system-bus")
                host_system_bus = v;
            else if (key == "--host-session-bus")
                host_session_bus = v;
            else if (key == "--flatseal")
                flatseal = v;
            else if (key == "--input-capture-backend") {
                check(v.rfind("org.freedesktop.impl.portal.desktop.", 0) == 0 && v.size() <= 255 &&
                          v.find_first_not_of(
                              "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == string::npos,
                      "expected a desktop portal backend name");
                input_backend = v;
            } else if (key == "--profile")
                profile = v;
            else if (key == "--dns-server")
                dns.push_back(v);
            else if (key == "--app-backend")
                backend = v;
            else if (key == "--chroot-socket")
                chroot_socket = v;
            else if (key == "--linux-document-root")
                documents = v;
            else
                throw std::runtime_error("unsupported option " + key);
        }
        check(getuid() != 0 && geteuid() == getuid(), "Run the desktop as the application UID");
        if (state.empty())
            state = bin.parent_path();
        check(state.is_absolute() && state != "/" && state.string().find_first_of(" \t\n!:") == string::npos,
              "use an absolute private state path without space, colon or !");
        check(backend == "auto" || backend == "proot" || backend == "chroot", "invalid app backend");
        if (prepared) {
            session = "/";
            if (!doctor && (command.empty() || !env("DISPLAY").empty()))
                display = local_display(env("DISPLAY"));
            else if (!command.empty())
                display.clear();
            check(state.lexically_normal() != "/work" && state.lexically_normal().string().rfind("/work/", 0) != 0,
                  "keep persistent state outside /work");
        } else if (session.empty())
            session = state / "session";
        if (source.empty())
            source = state;
        if (documents.empty())
            documents = state / "desktop-files";
        if (gpu.empty())
            gpu = bin.parent_path() / "android-gpu.tar.gz";
        for (auto &path : {state, source, session, documents})
            check(path.is_absolute() && path.string().find_first_of("!:\n") == string::npos,
                  "invalid session path");
        if (!chroot_socket.empty() && command.empty())
            check(backend != "proot", "--chroot-socket requires --app-backend=chroot or auto");
        if (!chroot_socket.empty())
            check(chroot_socket.is_absolute(), "absolute chroot socket required");
        if (backend == "chroot" && command.empty() && !doctor)
            check(!chroot_socket.empty(), "--app-backend=chroot requires --chroot-socket=PATH");
        check(!doctor || command.empty(), "doctor cannot run a command");
        check(profile.empty() || !command.empty(), "--profile requires --exec");
        check(!private_overrides || (!prepared && source != state), "--private-overrides requires a separate PRoot installation source");
        check(flatseal.empty() || (command.empty() && (source == state || private_overrides)),
              "--flatseal with --profiles-from requires --private-overrides");
    }
};

struct Desktop {
    Options o;
    Path w, proot, logs, fallback;
    std::map<string, Path> bindings;
    Args object_aliases, portal_bindings;
    bool virgl_ready = false;
    Args profiles;
    bool kill_exit = false, camera = false, mic = false, media = false, accelerated = false, owner = false;
    PreparedWork work;
    int lock = -1;
    struct Service {
        string name;
        std::unique_ptr<Process> process;
        bool required;
    };
    std::vector<Service> jobs;
    Audio pulse;
    explicit Desktop(Options options) : o(std::move(options))
    {
        fallback = o.state / "native" / o.prefix.relative_path();
        proot = env("FPC_CHROOT_PROOT", (o.prefix / "bin/proot").string());
        if (!executable(proot) && executable("/usr/bin/proot"))
            proot = "/usr/bin/proot";
        unsetenv("LD_PRELOAD");
        unsetenv("LD_LIBRARY_PATH");
        setenv("PATH", (o.prefix.string() + "/bin:/system/bin:/usr/bin:/bin").c_str(), 1);
    }
    ~Desktop()
    {
        if (owner) {
            std::error_code ec;
            fs::remove(o.state / "desktop.active", ec);
            for (auto it = jobs.rbegin(); it != jobs.rend(); ++it)
                it->process->stop();
            pulse.stop();
            fs::remove(w / "run/android-media", ec);
            if (!o.prepared) {
                if (w.parent_path() == o.state && w.filename().string().rfind("d.", 0) == 0)
                    fs::remove_all(w, ec);
            } else {
                try {
                    work.clean();
                } catch (const std::exception &e) {
                    std::cerr << "Session cleanup: " << e.what() << '\n';
                }
            }
            if (ec)
                std::cerr << "Session cleanup: " << ec.message() << '\n';
        }
        if (lock >= 0)
            close(lock);
    }
    Process &spawn(const string &name, const Args &cmd, const Env &vars = {}, bool required = true)
    {
        auto p = std::make_unique<Process>();
        write(logs / (name + ".log"), "");
        p->start(cmd, vars, logs / (name + ".log"));
        jobs.push_back({name, std::move(p), required});
        return *jobs.back().process;
    }
    Path program(const string &name)
    {
        for (Path base : {o.prefix, fallback, Path("/usr")})
            if (executable(base / "bin" / name))
                return base / "bin" / name;
        throw std::runtime_error("missing host program " + name);
    }
    void bind(const string &guest, const Path &host)
    {
        if (o.prepared) {
            if (owner)
                fs::create_directory_symlink(host, guest);
        } else {
            if (owner)
                fs::create_directories(guest.substr(6).empty() ? w : w / guest.substr(6));
            bindings[guest] = host;
        }
    }
    void paths()
    {
        logs = o.state / "desktop-logs";
        for (auto name : {"flatpak", "openbox"}) {
            Path path = o.session / "usr/bin" / name;
            check(executable(path), "missing Linux desktop executable " + path.string() + "; run doctor");
        }
        if (!o.prepared) {
            check(executable(proot), "Missing PRoot");
            if (owner) {
                kill_exit = run({proot, "--kill-on-exit", "--version"}, {}, logs / "proot.log", 5) == 0;
                if (kill_exit)
                    write(w / "run/kill-exit", "1");
            } else
                kill_exit = fs::exists(w / "run/kill-exit");
            setenv("PROOT_TMP_DIR", (w / "proot-tmp").c_str(), 1);
            bindings["/tmp"] = w / "x11-tmp";
            bindings["/etc/resolv.conf"] = w / "resolv.conf";
            if (fs::exists(w / "ca.crt"))
                bindings["/etc/ssl/certs/ca-certificates.crt"] = w / "ca.crt";
        }
        auto marker = w / "run/private-overrides";
        if (owner && o.private_overrides)
            write(marker, "1");
        const bool isolated = owner ? o.private_overrides : fs::exists(marker);
        for (string kind : {"installed", "calculator", "vscode", "kate", "chromium", "flatseal"}) {
            auto local = o.state / kind, deploy = o.source / kind / "flatpak";
            if (kind != "installed" && !fs::is_directory(deploy))
                continue;
            if (owner) {
                for (auto part : {"home", "cache", "config", "share"})
                    fs::create_directories(local / part);
                if (o.source == o.state || !fs::exists(deploy))
                    fs::create_directories(local / "flatpak");
            }
            string guest = "/work/" + kind;
            profiles.push_back(guest);
            bind(guest, local);
            if (o.source != o.state && fs::is_directory(deploy)) {
                check(!o.prepared, "Separate test profiles require PRoot");
                if (owner)
                    fs::create_directories(local / "flatpak");
                // PRoot's .l2s links can refer to the original absolute object store.
                // Make that same store visible to the outer Linux tools, without
                // rewriting any checkout or adding these paths to app mount rules.
                Path objects = deploy / "repo/objects";
                if (fs::is_directory(objects) && fs::canonical(objects) == objects)
                    append(object_aliases, {"-b", objects.string() + ":" + objects.string() + "!"});
                if (!isolated)
                    bind(guest + "/flatpak", deploy);
                else {
                    // Never mount the source overrides or their parent into a
                    // management session. Keep all override writes in --state.
                    auto root = local / "flatpak";
                    if (owner) {
                        check(!fs::is_symlink(local) && !fs::is_symlink(root) &&
                                  !fs::is_symlink(root / "overrides") &&
                                  fs::canonical(root) != fs::canonical(deploy),
                              "Expected a private installation profile");
                        fs::create_directories(root / "overrides");
                    }
                    for (string part : {"app", "runtime", "repo", "exports"}) {
                        if (!fs::is_directory(deploy / part))
                            continue;
                        if (owner)
                            fs::create_directories(root / part);
                        bind(guest + "/flatpak/" + part, deploy / part);
                    }
                }
            }
        }
        if (!o.flatseal.empty())
            check(std::find(profiles.begin(), profiles.end(), "/work/" + o.flatseal) != profiles.end(),
                  "unknown Flatseal profile");
        bind("/work/config", o.state / "desktop-config");
        bind("/work/permission-data", o.state / "desktop-data");
        bind("/work/share/Trash", o.state / "desktop-data/Trash");
        bind("/work/desktop-files", o.documents);
        bind("/work/linux-files", o.state / "linux-files");
    }
    Args linux_command(const Args &cmd, const string &profile = "", bool managed = true,
                       bool is_portal = false) const
    {
        string root = "/work";
        if (!profile.empty()) {
            root += "/" + profile;
            check(std::find(profiles.begin(), profiles.end(), root) != profiles.end(), "unknown profile");
        }
        Args args;
        if (!o.prepared) {
            args = {proot, "--link2symlink",       "-r", o.session,      "-w", root,
                    "-b",  w.string() + ":/work!", "-b", "/proc:/proc!", "-b", "/sys:/sys!",
                    "-b",  "/dev/null:/dev/null!", "-b", "/dev/urandom:/dev/urandom!"};
            if (managed && kill_exit)
                args.push_back("--kill-on-exit");
            for (auto &[guest, host] : bindings)
                append(args, {"-b", host.string() + ":" + guest + "!"});
            append(args, object_aliases);
            if (is_portal)
                append(args, portal_bindings);
            if (fs::exists("/dev/ptmx") && fs::is_directory("/dev/pts"))
                append(args, {"-b", "/dev/ptmx", "-b", "/dev/pts"});
        }
        append(args,
               {"/usr/bin/env", "-i", "PATH=/usr/bin:/bin", "HOME=" + root + "/home", "LANG=C.UTF-8", "USER=probe",
                "LOGNAME=probe", "XDG_RUNTIME_DIR=/work/run", "XDG_DATA_HOME=" + root + "/share",
                "XDG_CACHE_HOME=" + root + "/cache", "XDG_CONFIG_HOME=" + root + "/config",
                "FLATPAK_USER_DIR=" + root + "/flatpak", "FLATPAK_BWRAP=/work/broker/bwrap-shim",
                "DBUS_SESSION_BUS_ADDRESS=unix:path=/work/run/session-bus",
                "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/work/run/system-bus", "DISPLAY=" + o.display,
                "XDG_DATA_DIRS=/work/permission-data/dynamic:/usr/local/share:/usr/share",
                "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt"});
        if (o.prepared) {
            args.push_back("TMPDIR=/work/tmp");
            if (!env("XAUTHORITY").empty())
                args.push_back("XAUTHORITY=" + env("XAUTHORITY"));
        }
        if (!pulse.guest.empty())
            args.push_back("PULSE_SERVER=" + pulse.guest);
        append(args, cmd);
        return args;
    }
    void setup()
    {
        fs::create_directories(o.state);
        check(fs::canonical(o.state) == o.state, "state must be a canonical path");
        lock = open((o.state / "desktop.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        check(lock >= 0, "cannot open desktop.lock in " + o.state.string());
        check(!flock(lock, LOCK_EX | LOCK_NB), "desktop is already active or state does not support locking");
        for (auto name : {"desktop.active", "desktop.pending"})
            check(!unlink((o.state / name).c_str()) || errno == ENOENT, string("cannot remove stale ") + name);
        if (o.prepared) {
            w = "/work";
            work.acquire(w, o.state);
        } else {
            string pattern = (o.state / "d.XXXXXX").string();
            check(mkdtemp(pattern.data()), "cannot create desktop workspace");
            w = pattern;
        }
        owner = true;
        check((w / "run/pulse/native").string().size() < sizeof(sockaddr_un::sun_path),
              "state path too long for Unix sockets");
        for (auto dir : {"broker", "run/proxy-identities", "share/fonts", "tmp", "x11-tmp", "cache", "home",
                         "flatpak", "proot-tmp", "document-copies"})
            fs::create_directories(w / dir);
        for (auto dir :
             {"desktop-config", "desktop-data/flatpak/db", "desktop-data/Trash", "linux-files", "desktop-logs"})
            fs::create_directories(o.state / dir);
        fs::create_directories(o.documents);
        for (const auto &name : session_tools) {
            check(executable(o.bin / name), "missing executable " + (o.bin / name).string());
            fs::copy_file(o.bin / name, w / "broker" / name);
        }
        if (fs::exists(o.bin / "qt-tmpfile-compat.so"))
            fs::copy_file(o.bin / "qt-tmpfile-compat.so", w / "qt-tmpfile-compat.so");
        if (o.glycin) {
            fs::create_directory(w / "glycin-compat");
            fs::copy_file(o.bin / "glycin-compat.so", w / "glycin-compat/glycin-compat.so");
        }
        for (auto file : {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/Roboto-Regular.otf"})
            if (!access(file, R_OK)) {
                fs::copy_file(file, w / "share/fonts" / fs::path(file).filename());
                break;
            }
        paths();
        if (!o.prepared) {
            Args dns = {w / "broker/flatpak-compat-host", "dns", o.prefix / "etc/resolv.conf", w / "resolv.conf"};
            append(dns, o.dns);
            require(dns);
            if (!fs::exists(o.session / "etc/ssl/certs/ca-certificates.crt")) {
                require({w / "broker/flatpak-compat-host", "ca", w / "ca.crt"});
                if (fs::exists(w / "ca.crt"))
                    bindings["/etc/ssl/certs/ca-certificates.crt"] = w / "ca.crt";
            }
        }
        if (!o.software && o.backend != "chroot" && fs::is_regular_file(o.gpu)) {
            accelerated =
                !run({w / "broker/flatpak-compat-host", "gpu", o.gpu, w / "gpu"}, {}, logs / "gpu.log", 80);
        }
        virgl_ready = !o.software && !o.virgl.empty() && fpc_gpu::stage(o.virgl, o.bin, w);
        if (!o.software && !o.virgl.empty() && !virgl_ready)
            log("virgl=unavailable");
        log(accelerated || virgl_ready ? "graphics=auto" : "graphics=software");
    }
    void bus(string kind)
    {
        Path socket = w / "run" / (kind + "-bus"), conf = w / (kind + ".conf");
        write(conf, bus_config(w, kind));
        Env libs;
        if (!o.prepared)
            libs["LD_LIBRARY_PATH"] = (fallback / "lib").string() + ":" + (o.prefix / "lib").string();
        auto &child =
            spawn(kind + "-bus",
                  {program("dbus-daemon"), "--nofork", "--nopidfile", "--config-file=" + conf.string()}, libs);
        wait_socket(child, socket);
    }
    void broker()
    {
        Args b = {w / "broker/flatpak-compat-broker",
                  "--socket",
                  w / "broker/broker.sock",
                  "--guest-exec",
                  w / "broker/guest-exec",
                  "--app-backend",
                  o.backend,
                  "--proxy-identities",
                  w / "run/proxy-identities",
                  "--host-pty"};
        if (!o.chroot_socket.empty())
            append(b, {"--chroot-socket", o.chroot_socket, "--chroot-runtime-dir", w / "run"});
        if (o.backend != "chroot" && executable(proot)) {
            append(b, {"--proot", proot});
            if (kill_exit)
                b.push_back("--kill-on-exit");
        }
        if (accelerated)
            append(b, {"--android-gpu", w / "gpu"});
        if (virgl_ready)
            append(b, {"--virgl-socket", o.virgl});
        for (auto path : {w, Path("/proc"), Path("/sys"), Path("/dev/null"), o.documents, o.state / "linux-files",
                          o.state / "desktop-config", o.state / "desktop-data"})
            append(b, {"--allow-source", path});
        for (auto &guest : profiles) {
            auto profile = o.state / Path(guest).filename();
            append(b, {"--allow-source", profile});
            if (o.source == o.state && access((profile / "flatpak").c_str(), W_OK) == 0)
                append(b, {"--link2symlink-installation", profile / "flatpak"});
        }
        if (!o.prepared) {
            append(b, {"--allow-source", o.session, "--map-source", "/", o.session, "--map-source", "/work", w});
            for (auto d : {"/proc", "/sys", "/dev/null"})
                append(b, {"--map-source", d, d});
            for (auto &[guest, host] : bindings)
                append(b, {"--allow-source", host, "--map-source", guest, host});
        } else {
            b.push_back("--limit-proxy-root-binds");
            for (string d : {"/usr", "/etc", "/tmp/.X11-unix", "/lib", "/lib64", "/opt", "/var/cache/fontconfig",
                             "/var/lib/dbus/machine-id"})
                if (fs::exists(d))
                    append(b, {"--allow-source", d});
            if (!env("XAUTHORITY").empty())
                append(b, {"--allow-source", env("XAUTHORITY")});
        }
        auto &child = spawn("broker", b);
        wait_socket(child, w / "broker/broker.sock", 300);
    }
    void devices()
    {
        if (!o.pairing.empty()) {
            struct stat st {
            };
            check(!lstat(o.pairing.c_str(), &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
                      !(st.st_mode & 077) && st.st_size > 0 && st.st_size < 128,
                  "provide an app-owned private media pairing file (0600)");
            Path pair = w / "run/android-media", status = w / "run/media-status";
            fs::copy_file(o.pairing, pair);
            if (!run({w / "broker/flatpak-compat-host", "media", pair, "status"}, {}, status, 14,
                     logs / "media.log")) {
                int a, b, c;
                if (std::ifstream(status) >> a >> b >> c) {
                    mic = a;
                    camera = b;
                    media = true;
                }
            }
            if (!media) {
                fs::remove(pair);
                log("media_bridge=unavailable");
            }
            if (camera && !fs::exists(o.session / "opt/fpc-pipewire/share/camera-frames")) {
                camera = false;
                log("camera=missing-pipewire-overlay");
            }
            log("android_media microphone=" + std::to_string(mic) + " camera=" + std::to_string(camera));
        }
        if (o.audio || mic)
            pulse.start(w, logs, o.prefix, fallback, mic);
        if (o.cast)
            check(executable(o.session / "opt/fpc-pipewire/bin/fpc-x11-stream"), "missing screencast overlay");
        if (o.prepared) {
            check(fs::is_socket(x_socket(o.display)), "missing local X11 socket " + x_socket(o.display).string());
            return;
        }
        auto loader = o.prefix / "libexec/termux-x11/loader.apk";
        check(fs::is_regular_file(loader), "Termux:X11 loader is missing");
        Env vars = {{"TMPDIR", w / "x11-tmp"}, {"CLASSPATH", loader}};
        LoaderMode mode(o.prefix / "lib/libXlorie.so");
        auto &x = spawn("x11",
                        {"/system/bin/app_process", "-Xnoimage-dex2oat", "/", "com.termux.x11.Loader", o.display,
                         "-nolisten", "tcp", "-legacy-drawing"},
                        vars);
        wait_socket(x, w / "x11-tmp/.X11-unix/X0", 250);
        mode.restore();
    }
    void catalog()
    {
        string dirs;
        for (auto &d : profiles)
            dirs += (dirs.empty() ? "" : " ") + d;
        auto handler = [&](Args a) {
            a.insert(a.begin(), "/work/broker/flatpak-compat-desktop");
            require(linux_command(a), {}, logs / "catalog.log", 70);
        };
        Args base = {"/usr/bin/flatpak",
                     "run",
                     "--user",
                     "--socket=x11",
                     "--nosocket=wayland",
                     "--no-a11y-bus",
                     "--no-documents-portal",
                     "--filesystem=/work/linux-files",
                     "--nosocket=session-bus",
                     "--no-talk-name=org.freedesktop.impl.portal.PermissionStore",
                     "--talk-name=org.freedesktop.portal.Desktop",
                     "--talk-name=org.freedesktop.portal.Documents",
                     "--talk-name=org.freedesktop.portal.Flatpak",
                     "--env=GTK_USE_PORTAL=1"};
        base.push_back(pulse.guest.empty() ? "--nosocket=pulseaudio" : "--socket=pulseaudio");
        if (o.glycin)
            base.push_back("--filesystem=/work/glycin-compat:ro");
        if (o.glycin)
            base.push_back("--env=LD_PRELOAD=/work/glycin-compat/glycin-compat.so");
        Args prepare = {"prepare", dirs};
        append(prepare, base);
        append(prepare, {"--nodevice=dri", "--env=GDK_BACKEND=x11", "--env=GSK_RENDERER=cairo",
                         "--env=QT_QPA_PLATFORM=xcb", "--env=LIBGL_ALWAYS_SOFTWARE=1"});
        handler(prepare);
        // Keep the nonstandard executable confined to its own deployment.
        Args code = {"rule", "/work/catalog/rules", "com.visualstudio.code"};
        append(code, base);
        append(code,
               {"--nosocket=ssh-auth", "--nofilesystem=host:reset", "--nodevice=all",
                "--command=/app/extra/vscode/code", "com.visualstudio.code", "--no-sandbox", "--disable-gpu",
                "--disable-dev-shm-usage", "--ozone-platform=x11", "--new-window", "--window-size=1050,1300"});
        handler(code);
        if (!o.flatseal.empty()) {
            string target = "/work/" + o.flatseal;
            string installation = target + "/flatpak";
            const string id = "com.github.tchx84.Flatseal";
            Args manage = {"rule", "/work/catalog/rules", id};
            for (const auto &option : base)
                if (option != "--no-talk-name=org.freedesktop.impl.portal.PermissionStore" &&
                    option != "--env=GTK_USE_PORTAL=1" && option != "--filesystem=/work/linux-files")
                    manage.push_back(option);
            append(manage,
                   {"--env=GTK_USE_PORTAL=0", "--env=GTK_A11Y=none", "--env=GDK_BACKEND=x11",
                    "--env=GSK_RENDERER=cairo", "--nodevice=dri", "--nofilesystem=host:reset",
                    "--filesystem=" + installation + "/app:ro",
                    "--filesystem=" + installation + "/overrides:create", "--env=FLATPAK_USER_DIR=" + installation,
                    "--talk-name=org.freedesktop.impl.portal.PermissionStore", id});
            handler(manage);
        }
        handler({"refresh"});
    }
    // Pass individual host sockets only to the desktop portal. Never add them
    // to the broker's application source list or the general guest bindings.
    void optional_socket(Args &portal, const string &name, const Path &source)
    {
        if (source.empty())
            return;
        std::error_code ec;
        struct stat st {};
        auto path = fs::canonical(source, ec);
        if (!source.is_absolute() || ec || lstat(source.c_str(), &st) || !S_ISSOCK(st.st_mode) ||
            (st.st_uid != getuid() && !(name == "host-system-bus" && st.st_uid == 0)) ||
            path.string().find_first_of(":!\r\n") != string::npos ||
            path.string().size() >= sizeof(sockaddr_un::sun_path) || access(path.c_str(), W_OK)) {
            log(name + "=unavailable");
            return;
        }
        if (!o.prepared) {
            string guest = "/work/run/" + name + ".sock";
            append(portal_bindings, {"-b", path.string() + ":" + guest + "!"});
            path = guest;
        }
        append(portal, {"--" + name, path});
    }
    void service(string label, const string &name, const Args &args)
    {
        auto &server = spawn(label, linux_command(args, "", true, label == "portal"));
        const bool optional = label == "portal" &&
                              (!o.host_system_bus.empty() || !o.host_session_bus.empty() || !o.usb_bridge.empty());
        const int attempts = optional ? 44 : 18;
        for (int i = 0; i < attempts && !stopped && server.running(); ++i) {
            Path out = w / "run/owner";
            write(out, "");
            int rc = run(linux_command({"/usr/bin/gdbus", "call", "--session", "--timeout", "3", "--dest",
                                        "org.freedesktop.DBus", "--object-path", "/org/freedesktop/DBus",
                                        "--method", "org.freedesktop.DBus.NameHasOwner", name}),
                         {}, out, 6);
            if (!rc && read(out).find("(true,") != string::npos) {
                log(label + "=ready");
                return;
            }
            pause_ms(120);
        }
        throw std::runtime_error(label + " did not acquire " + name);
    }
    void services()
    {
        spawn("openbox", linux_command({"/usr/bin/openbox", "--config-file", "/work/catalog/rc.xml"}));
        service("permissions", "org.freedesktop.impl.portal.PermissionStore",
                {"/usr/bin/env", "XDG_DATA_HOME=/work/permission-data", "/usr/libexec/xdg-permission-store"});
        Args dunst = {"/usr/bin/dunst"};
        if (!fs::exists(o.state / "desktop-config/dunst/dunstrc") &&
            !fs::exists(o.state / "desktop-config/dunst/dunstrc.d")) {
            write(w / "dunstrc", "[global]\nmouse_left_click = do_action, close_current\n");
            append(dunst, {"-config", "/work/dunstrc"});
        }
        service("dunst", "org.freedesktop.Notifications", dunst);
        Args envs = {"/usr/bin/env",      "GTK_USE_PORTAL=0", "GDK_BACKEND=x11",
                     "GIO_USE_VFS=local", "NO_AT_BRIDGE=1",   "GSETTINGS_BACKEND=keyfile"};
        if (o.tools) {
            Args print = envs;
            print.push_back("/usr/libexec/xdg-desktop-portal-gtk");
            service("gtk-print", "org.freedesktop.impl.portal.desktop.gtk", print);
            auto report = w / "run/folder-handler";
            if (!run(linux_command({"/usr/bin/gio", "mime", "inode/directory"}), {}, report) &&
                read(report).find("No default applications") == 0)
                run(linux_command({"/usr/bin/gio", "mime", "inode/directory", "pcmanfm.desktop"}), {},
                    logs / "catalog.log");
        }
        Args portal = envs;
        append(portal, {"/work/broker/flatpak-compat-portal", "--app-identities", "/work/run/proxy-identities",
                        "--document-root", "/work/desktop-files", "--file-root", "/work/linux-files",
                        "--file-handoff", o.state / "linux-files", "--notifications", "/work/run/proxy-identities",
                        "--notification-permissions", "--background-autostart"});
        if (o.tools)
            portal.push_back("--gtk-print-backend");
        if (o.remote)
            portal.push_back("--remote-clipboard");
        if (!o.input_backend.empty())
            append(portal, {"--input-capture-backend", o.input_backend});
        if (o.cast)
            portal.push_back("--screencast");
        if (camera)
            append(portal, {"--android-camera", "/work/run/android-media"});
        if (media)
            append(portal, {"--android-media-status", "/work/run/android-media"});
        if (!pulse.guest.empty())
            append(portal, {"--notification-audio", "/work/run/notification-audio"});
        optional_socket(portal, "host-session-bus", o.host_session_bus);
        optional_socket(portal, "host-system-bus", o.host_system_bus);
        optional_socket(portal, "usb-bridge", o.usb_bridge);
        service("portal", "org.freedesktop.portal.Desktop", portal);
        Args spawnargs = {"/work/broker/flatpak-compat-spawn", "/work/run/proxy-identities"};
        for (auto &d : profiles)
            append(spawnargs, {"--profile", d});
        service("spawn", "org.freedesktop.portal.Flatpak", spawnargs);
        spawn("autostart", linux_command({"/work/broker/flatpak-compat-desktop", "session-autostart"}), {}, false);
    }
    int diagnose()
    {
        int failures = 0;
        auto report = [&](bool ok, const string &message, bool required = true) {
            if (!ok && required)
                ++failures;
            std::cout << (ok ? "ok " : required ? "error " : "optional ") << message << '\n';
        };
        auto test = [&](auto fn) {
            try { fn(); } catch (const std::exception &e) { report(false, e.what()); }
        };
        std::cout << "uid=" << getuid() << " outer=" << (o.prepared ? "chroot" : "proot")
                  << " inner=" << o.backend << " state=" << o.state.string() << "\n";
        test([&] {
            Path parent = o.state;
            while (!fs::exists(parent) && parent != parent.root_path())
                parent = parent.parent_path();
            report(fs::weakly_canonical(o.state) == o.state && fs::is_directory(parent) &&
                       !access(parent.c_str(), W_OK | X_OK), "canonical writable state or parent " + parent.string());
            auto socket = (o.prepared ? Path("/work") : o.state / "d.XXXXXX") / "run/pulse/native";
            report(socket.string().size() < sizeof(sockaddr_un::sun_path), "Unix socket path length");
            if (fs::exists(o.state / "desktop.lock")) {
                lock = open((o.state / "desktop.lock").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                report(lock >= 0 && !flock(lock, LOCK_SH | LOCK_NB), "desktop state available for startup");
            }
        });
        for (const auto &file : runtime_files())
            report(executable(o.bin / file), "runtime " + (o.bin / file).string(),
                   std::find(session_tools.begin(), session_tools.end(), file) != session_tools.end() ||
                       (file == "glycin-compat.so" && o.glycin));
        for (auto file : {"usr/bin/env", "usr/bin/flatpak", "usr/bin/openbox", "usr/bin/gio",
                          "usr/bin/gdbus", "usr/bin/dunst", "usr/libexec/xdg-permission-store",
                          "usr/bin/xdg-dbus-proxy"})
            report(executable(o.session / file), "Linux desktop " + (o.session / file).string());
        test([&] { report(true, "host D-Bus " + program("dbus-daemon").string()); });
        if (o.prepared) {
            test([&] { work.acquire("/work", o.state, true); report(true, "prepared /work"); });
            test([&] {
                auto socket = x_socket(env("DISPLAY"));
                report(fs::is_socket(socket), "local X11 socket " + socket.string());
            });
        } else {
            report(fs::is_regular_file(o.prefix / "libexec/termux-x11/loader.apk"), "Termux:X11 loader.apk");
            report(executable("/system/bin/app_process"), "Android app_process");
            report(fs::is_directory(o.source), "profile source " + o.source.string(), o.source != o.state);
        }
        bool helper = !o.chroot_socket.empty() && fs::is_socket(o.chroot_socket);
        bool kgsl = !o.software && o.backend != "chroot" && !access("/dev/kgsl-3d0", R_OK | W_OK) &&
                    !access("/dev/dma_heap/system", R_OK) && fs::is_regular_file(o.gpu) && !access(o.gpu.c_str(), R_OK);
        if (!o.prepared || o.backend == "proot" || (o.backend == "auto" && (!helper || kgsl)))
            report(executable(proot), "PRoot " + proot.string());
        if (o.backend != "proot")
            report(helper, "chroot helper socket (--chroot-socket)", o.backend == "chroot");
        Path audio = executable(o.prefix / "bin/pulseaudio") ? o.prefix : fallback;
        report(executable(audio / "bin/pulseaudio") && executable(audio / "bin/pactl"), "PulseAudio tools", o.audio);
        report(executable(o.session / "opt/fpc-pipewire/bin/fpc-x11-stream"), "PipeWire overlay", o.cast);
        report(executable(o.session / "usr/libexec/xdg-desktop-portal-gtk"), "GTK print backend", o.tools);
        if (!o.pairing.empty()) {
            struct stat st {};
            report(!lstat(o.pairing.c_str(), &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
                       !(st.st_mode & 077) && st.st_size > 0 && st.st_size < 128, "private media pairing file");
        }
        if (!o.software) {
            report(kgsl, "KGSL devices and bundle " + o.gpu.string() + " (runtime probe still required)", false);
            report(!o.virgl.empty() && fs::is_socket(o.virgl) && !fs::is_symlink(o.virgl),
                   "VirGL socket (runtime probe still required)", false);
        }
        std::cout << "required_failures=" << failures << '\n';
        return failures ? 1 : 0;
    }
    int handoff()
    {
        Args request = {"/work/broker/flatpak-compat-desktop", "handoff-open"};
        append(request, o.command);
        auto cmd = linux_command(request, o.profile, false);
        auto output = logs / "open.log";
        int fd[2];
        check(!pipe2(fd, O_CLOEXEC), "cannot create opener status pipe");
        Process tracer;
        try {
            tracer.start(cmd, {}, {}, output, fd[1], false);
        } catch (...) {
            close(fd[0]);
            close(fd[1]);
            throw;
        }
        close(fd[1]);
        pollfd reply{fd[0], POLLIN, 0};
        string response;
        while (!stopped && response.size() < 64) {
            int rc = poll(&reply, 1, 250);
            if (rc < 0 && errno != EINTR)
                break;
            if (!rc && !tracer.running())
                break;
            if (rc <= 0)
                continue;
            char buf[64];
            auto n = ::read(fd[0], buf, sizeof buf);
            if (n <= 0)
                break;
            response.append(buf, n);
            if (response.find('\n') != string::npos)
                break;
        }
        close(fd[0]);
        int code = -1;
        check(sscanf(response.c_str(), "open-status=%d", &code) == 1 && code >= 0 && code <= 255,
              "no opener response; check " + output.string());
        // On a successful handoff the tracer belongs to the opened app.
        // Neither the caller's terminal nor its output pipe stays attached.
        if (!code)
            tracer.pid = -1;
        else
            std::cerr << "Opener failed (" << code << "); see " << output.string() << '\n';
        return code;
    }
    int enter()
    {
        lock = open((o.state / "desktop.lock").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        check(lock >= 0 && flock(lock, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK,
              "no running desktop for this state");
        std::ifstream file(o.state / "desktop.active");
        int pid;
        string name;
        check(bool(file >> pid >> name) && pid > 1 && kill(pid, 0) == 0 && name.find('/') == string::npos &&
                  name.find("d.") == 0 && o.prepared == (name == "d.chroot"),
              "desktop is not ready or the outer backend does not match");
        string display;
        if (file >> display) {
            display = local_display(display);
            auto screen = [](const string &s) { return s.find('.') == string::npos ? s + ".0" : s; };
            check(o.display.empty() || screen(display) == screen(o.display), "DISPLAY does not match the running desktop");
            o.display = display;
        } else if (o.display.empty())
            o.display = local_display(env("DISPLAY"));
        w = o.prepared ? Path("/work") : o.state / name;
        check(fs::is_socket(w / "run/session-bus"), "no session bus");
        paths();
        if (fs::is_socket(w / "run/pulse/native"))
            pulse.guest = "unix:/work/run/pulse/native";
        if (!o.prepared && opener(o.command))
            return handoff();
        return run(linux_command(o.command, o.profile), {}, {}, 0);
    }
    int main()
    {
        if (o.doctor)
            return diagnose();
        if (!o.command.empty())
            return enter();
        setup();
        bus("system");
        bus("session");
        broker();
        devices();
        catalog();
        services();
        write(o.state / "desktop.pending",
              std::to_string(getpid()) + " " + (o.prepared ? "d.chroot" : w.filename().string()) +
                  " " + o.display + "\n");
        fs::rename(o.state / "desktop.pending", o.state / "desktop.active");
        log("desktop_installed_ready=1 uid=" + std::to_string(getuid()) + " work=" + w.string());
        while (!stopped) {
            pulse.service();
            for (auto &job : jobs)
                if (!job.process->running() && job.required) {
                    if (job.name == "openbox" && !job.process->status)
                        return 0;
                    throw std::runtime_error(job.name + " exited with status " +
                                             std::to_string(job.process->status));
                }
            pause_ms(125);
        }
        return 0;
    }
};
} // namespace launch
int main(int argc, char **argv)
try {
    using namespace launch;
    if (argc == 2 && string(argv[1]) == "--help") {
        log("flatpak-compat-launch install --prefix=DIR\n"
            "flatpak-compat-launch doctor [desktop options]\n"
            "flatpak-compat-launch [--prepared-chroot] desktop --installed --state=DIR [--session=ROOT] "
            "[--profiles-from=DIR [--private-overrides]]\n"
            "  [--audio] [--linux-portal-tools] [--linux-screencast] [--linux-remote-desktop] "
            "[--android-media=FILE] [--flatseal=PROFILE] [--input-capture-backend=NAME]\n"
            "  [--app-backend=auto|proot|chroot] [--chroot-socket=PATH] [--linux-document-root=DIR] "
            "[--dns-server=IP]\n"
            "  [--virgl-socket=PATH] [--usb-bridge=PATH] [--host-system-bus=PATH] [--host-session-bus=PATH]\n"
            "  [--software-rendering] [--gpu-bundle=FILE] [--glycin-compat] [--profile=NAME --exec "
            "/absolute/program args...]");
        return 0;
    }
    umask(077);
    if (argc > 1 && string(argv[1]) == "install") {
        check(argc == 3 && string(argv[2]).find("--prefix=") == 0, "usage: install --prefix=/private/dir");
        return install(fs::canonical("/proc/self/exe").parent_path(), string(argv[2]).substr(9));
    }
    for (int s : {SIGTERM, SIGINT, SIGHUP})
        signal(s, [](int signal) { stopped = signal; });
    signal(SIGPIPE, SIG_IGN);
    return Desktop(Options(argc, argv)).main();
} catch (const std::exception &e) {
    std::cerr << "flatpak-compat-launch: " << e.what() << std::endl;
    return 1;
}
