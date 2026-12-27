#include "native-documents.hh"
#include <glib-unix.h>
#include <sys/wait.h>
#include <spawn.h>
#include <csignal>
#include <set>

namespace
{
using namespace desk;
constexpr auto name = "org.freedesktop.portal.Flatpak", path = "/org/freedesktop/portal/Flatpak";
constexpr auto xml = R"(<node><interface name="org.freedesktop.portal.Flatpak">
<property name="version" type="u" access="read"/><property name="supports" type="u" access="read"/>
<method name="Spawn">
  <arg type="ay"/><arg type="aay"/><arg type="a{uh}"/><arg type="a{ss}"/>
  <arg type="u"/><arg type="a{sv}"/><arg type="u" direction="out"/>
</method>
<method name="SpawnSignal"><arg type="u"/><arg type="u"/><arg type="b"/></method>
<signal name="SpawnStarted"><arg type="u"/><arg type="u"/></signal>
<signal name="SpawnExited"><arg type="u"/><arg type="u"/></signal>
</interface></node>)";
using Var = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
Var at(GVariant *v, int i) { return {g_variant_get_child_value(v, i), g_variant_unref}; }
void valid(bool cond, const char *why)
{
    if (!cond)
        throw std::invalid_argument(why);
}
void environment_name(const string &key)
{
    valid(!key.empty() && (g_ascii_isalpha(key.front()) || key.front() == '_') &&
              std::all_of(key.begin(), key.end(), [](char c) { return g_ascii_isalnum(c) || c == '_'; }),
          "Invalid environment variable");
}
Args unset_options(GVariant *options)
{
    valid(g_variant_is_of_type(options, G_VARIANT_TYPE("as")), "Expected variables to unset");
    Args result;
    GVariantIter iter;
    g_variant_iter_init(&iter, options);
    const char *key;
    while (g_variant_iter_next(&iter, "&s", &key)) {
        environment_name(key);
        result.emplace_back(string("--unset-env=") + key);
    }
    return result;
}
string bytes(GVariant *v)
{
    gsize n;
    auto *data = static_cast<const char *>(g_variant_get_fixed_array(v, &n, 1));
    if (n && data[n - 1] == 0)
        --n;
    valid(!n || !memchr(data, 0, n), "NUL in argument");
    return n ? string(data, n) : "";
}
struct Child {
    string sender, instance;
    guint flags = 0, timer = 0;
    pid_t pid = 0;
    std::unique_ptr<Fd> pipe;
    gint64 until = 0;
    ~Child()
    {
        if (timer)
            g_source_remove(timer);
    }
};
struct Spawn {
    GDBusConnection *bus;
    fs::path ids;
    std::map<string, fs::path> apps;
    std::vector<fs::path> profiles;
    std::map<pid_t, Child> children;
    Spawn(GDBusConnection *b, const fs::path &dir) : bus(b), ids(dir) {}
    void emit(Child &c, const char *event, guint result)
    {
        g_dbus_connection_emit_signal(bus, c.sender.c_str(), path, name, event,
                                      g_variant_new("(uu)", guint(c.pid), result), nullptr);
        g_print("%s pid=%d result=%u\n", event, c.pid, result);
    }
    bool started(Child &c)
    {
        if (g_get_monotonic_time() > c.until)
            return false;
        if (c.pipe) {
            char buf[64];
            auto n = read(c.pipe->n, buf, sizeof(buf));
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                return true;
            if (n < 1)
                return false;
            c.pipe.reset();
            c.instance.assign(buf, n);
            while (!c.instance.empty() && strchr("\r\n", c.instance.back()))
                c.instance.pop_back();
            if (c.instance.empty() || c.instance.size() > 20 ||
                c.instance.find_first_not_of("0123456789") != string::npos)
                return false;
        }
        try {
            auto j = load(fs::path(g_get_user_runtime_dir()) / ".flatpak" / c.instance / "bwrapinfo.json");
            auto *v = json_object_object_get(j.get(), "child-pid");
            if (!json_object_is_type(v, json_type_int) || json_object_get_int(v) <= 0)
                return false;
            // Both backends use the caller's PID namespace. The reported
            // child is the guest executable, not the launcher process.
            emit(c, "SpawnStarted", (c.flags & (32 | 128)) ? json_object_get_int(v) : 0);
            return false;
        } catch (const std::exception &) {
            return true;
        }
    }
    struct Watch {
        Spawn *service;
        pid_t pid;
    };
    void monitor(pid_t pid, const char *owner, guint flags, std::unique_ptr<Fd> read_end)
    {
        auto &c = children[pid];
        c.sender = owner;
        c.pid = pid;
        c.flags = flags;
        c.pipe = std::move(read_end);
        c.until = g_get_monotonic_time() + 30000000;
        // Reap on the same thread that called posix_spawn. A GLib worker
        // waiting on behalf of a PRoot tracee can leave the child as a zombie.
        c.timer = g_timeout_add_full(
            G_PRIORITY_DEFAULT, 50,
            +[](gpointer p) -> gboolean {
                auto &w = *static_cast<Watch *>(p);
                auto &self = *w.service;
                auto it = self.children.find(w.pid);
                if (it == self.children.end())
                    return G_SOURCE_REMOVE;
                auto &child = it->second;
                int status = 0;
                auto waited = waitpid(w.pid, &status, WNOHANG);
                if (waited < 0 && errno == EINTR)
                    return G_SOURCE_CONTINUE;
                if ((child.pipe || !child.instance.empty()) && !self.started(child)) {
                    child.pipe.reset();
                    child.instance.clear();
                }
                if (!waited)
                    return G_SOURCE_CONTINUE;
                if (waited < 0) {
                    g_printerr("Spawn wait failed pid=%d\n", w.pid);
                    status = 125 << 8;
                }
                self.emit(child, "SpawnExited", guint(status));
                child.timer = 0;
                self.children.erase(it);
                return G_SOURCE_REMOVE;
            },
            new Watch{this, pid}, +[](gpointer p) { delete static_cast<Watch *>(p); });
    }
    struct FileActions {
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attr;
        FileActions()
        {
            check(!posix_spawn_file_actions_init(&actions) && !posix_spawnattr_init(&attr),
                  "Cannot initialize spawn");
            check(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID), "Cannot configure session");
            check(!posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0),
                  "Cannot redirect input");
        }
        void dup(int from, int to)
        {
            check(!posix_spawn_file_actions_adddup2(&actions, from, to), "Cannot forward fd");
        }
        ~FileActions()
        {
            posix_spawn_file_actions_destroy(&actions);
            posix_spawnattr_destroy(&attr);
        }
    };
    guint spawn(const char *owner, GVariant *params, GDBusMethodInvocation *call)
    {
        auto id = identity(bus, ids, owner);
        auto app = application(id);
        if (app.empty() || !fs::is_regular_file(id.string() + ".flatpak-info"))
            return 0;
        auto meta = keyfile(id.string() + ".flatpak-info");
        auto field = [&](const char *key, const char *section = "Instance") {
            return take(g_key_file_get_string(meta.get(), section, key, nullptr));
        };
        if (field("name", "Application") != app)
            return 0;
        fs::path profile;
        if (apps.count(app))
            profile = apps.at(app);
        else
            for (auto &root : profiles)
                if (within(fs::path(field("app-path")).lexically_normal(), root / "flatpak/app" / app)) {
                    profile = root;
                    break;
                }
        if (profile.empty())
            return 0;
        auto cwd = bytes(at(params, 0).get());
        auto args = at(params, 1), map = at(params, 2), environment = at(params, 3), options = at(params, 5);
        guint flags = g_variant_get_uint32(at(params, 4).get()), sandbox = 0;
        valid(!(flags & ~255U), "Unsupported spawn flags");
        Args unset;
        std::set<string> seen;
        for (gsize i = 0; i < g_variant_n_children(options.get()); i++) {
            auto pair = at(options.get(), i);
            string key = g_variant_get_string(at(pair.get(), 0).get(), nullptr);
            Var value(g_variant_get_variant(at(pair.get(), 1).get()), g_variant_unref);
            valid(seen.insert(key).second, "Duplicate Spawn option");
            if (key == "unset-env") {
                unset = unset_options(value.get());
            } else if (key == "sandbox-flags") {
                valid(g_variant_is_of_type(value.get(), G_VARIANT_TYPE_UINT32), "Expected sandbox flags");
                sandbox = g_variant_get_uint32(value.get());
                valid(!(sandbox & ~31U), "Unknown sandbox flag");
            } else {
                valid((key == "sandbox-expose-fd" || key == "sandbox-expose-fd-ro") &&
                          g_variant_is_of_type(value.get(), G_VARIANT_TYPE("ah")),
                      "Unknown Spawn option");
                auto n = g_variant_n_children(value.get());
                valid(n <= 32 && (!n || key == "sandbox-expose-fd-ro"), "Writable exposure unsupported");
                for (gsize j = 0; j < n; ++j) {
                    Fd fd(Shared::extract(call, g_variant_get_handle(at(value.get(), j).get())));
                    struct stat info {
                    };
                    int mode = fcntl(fd.n, F_GETFL);
                    valid(!fstat(fd.n, &info) && !S_ISLNK(info.st_mode) && mode >= 0 && (mode & O_PATH),
                          "Expected O_PATH");
                    bool same = false;
                    auto source = fs::read_symlink(descriptor_path(fd.n)).string();
                    for (auto key : {"app-path", "runtime-path"}) {
                        auto deployment = fs::path(field(key)).lexically_normal();
                        if (!within(deployment, profile / "flatpak") || (flags & 2))
                            continue;
                        auto suffix = "/" + deployment.lexically_relative(profile.parent_path()).string() + "/";
                        auto pos = source.find(suffix);
                        if (pos == string::npos)
                            continue;
                        auto target = deployment / source.substr(pos + suffix.size());
                        struct stat st {
                        };
                        if (!stat(target.c_str(), &st) && st.st_dev == info.st_dev && st.st_ino == info.st_ino)
                            same = true;
                    }
                    if (!same)
                        g_printerr("SpawnReadonlyExposureUnavailable\n");
                }
            }
        }
        valid(g_variant_n_children(args.get()) > 0, "Command required");
        auto command = bytes(at(args.get(), 0).get());
        valid(!command.empty(), "Command required");
        Args cmd = {"/usr/bin/flatpak",      "run",           "--user",
                    "--no-documents-portal", "--no-a11y-bus", "--nofilesystem=host:reset",
                    "--command=" + command};
        if (!cwd.empty()) {
            valid(cwd[0] == '/', "Expected absolute path");
            for (auto &s : fs::path(cwd))
                valid(s != "..", "Invalid cwd");
            cmd.push_back("--cwd=" + cwd);
        }
        for (gsize i = 0; i < g_variant_n_children(environment.get()); ++i) {
            const char *k, *v;
            g_variant_get_child(environment.get(), i, "{&s&s}", &k, &v);
            environment_name(k);
            cmd.emplace_back(string("--env=") + k + "=" + v);
        }
        cmd.insert(cmd.end(), unset.begin(), unset.end());
        for (auto key : {"arch", "branch"})
            if (valid_id(field(key)))
                cmd.emplace_back(string("--") + key + "=" + field(key));
        if (!(flags & 2))
            for (auto key : {"app-commit", "runtime-commit"}) {
                auto v = field(key);
                if (v.size() == 64 && v.find_first_not_of("0123456789abcdef") == string::npos)
                    cmd.push_back((string(key) == "app-commit" ? "--commit=" : "--runtime-commit=") + v);
            }
        auto has = [&](const string &value, const char *key = "sockets") {
            return (";" + field(key, "Context") + ";").find(";" + value + ";") != string::npos;
        };
        if (flags & 4) {
            cmd.push_back("--sandbox");
            if (sandbox & 1)
                for (auto socket : {"x11", "fallback-x11", "wayland"})
                    if (has(socket))
                        cmd.emplace_back(string("--socket=") + socket);
            if ((sandbox & 2) && has("pulseaudio"))
                cmd.push_back("--socket=pulseaudio");
            if ((sandbox & 4) && (has("all", "devices") || has("dri", "devices")))
                cmd.push_back("--device=dri");
            if (sandbox & 8)
                cmd.push_back("--session-bus");
            if (sandbox & 16)
                cmd.push_back("--a11y-bus");
        }
        cmd.push_back(has("network", "shared") && !(flags & 8) ? "--share=network" : "--unshare=network");
        char **env = (flags & 1) ? nullptr : g_get_environ();
        if (flags & 1)
            for (auto key : {"PATH", "DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS",
                             "DBUS_SYSTEM_BUS_ADDRESS", "FLATPAK_BWRAP", "PULSE_SERVER", "SSL_CERT_FILE", "LANG"})
                if (auto *v = g_getenv(key))
                    env = g_environ_setenv(env, key, v, true);
        for (auto &[k, v] : std::map<string, string>{{"HOME", "home"},
                                                     {"XDG_DATA_HOME", "share"},
                                                     {"XDG_CACHE_HOME", "cache"},
                                                     {"XDG_CONFIG_HOME", "config"},
                                                     {"FLATPAK_USER_DIR", "flatpak"}})
            env = g_environ_setenv(env, k.c_str(), (profile / v).c_str(), true);
        std::unique_ptr<char *, decltype(&g_strfreev)> envp(env, g_strfreev);
        valid(g_variant_n_children(map.get()) <= 32, "Too many file descriptors");
        std::map<guint, int> targets;
        int first = 10;
        for (gsize i = 0; i < g_variant_n_children(map.get()); ++i) {
            guint target;
            int handle;
            g_variant_get_child(map.get(), i, "{uh}", &target, &handle);
            valid(target <= 1023 && targets.emplace(target, handle).second, "Invalid target descriptor");
            first = std::max(first, int(target) + 1);
        }
        std::vector<Fd> sources;
        FileActions actions;
        std::unique_ptr<Fd> read_end, write_end;
        if (flags & 64) {
            int pipe[2];
            check(!pipe2(pipe, O_CLOEXEC | O_NONBLOCK), "Cannot create instance pipe");
            read_end = std::make_unique<Fd>(pipe[0]);
            write_end = std::make_unique<Fd>(pipe[1]);
            sources.emplace_back(fcntl(pipe[1], F_DUPFD_CLOEXEC, first));
            int target = sources.back().n;
            actions.dup(pipe[1], target);
            cmd.push_back("--instance-id-fd=" + std::to_string(target));
        }
        for (auto &[to, index] : targets) {
            Fd in(Shared::extract(call, index));
            sources.emplace_back(fcntl(in.n, F_DUPFD_CLOEXEC, first));
            actions.dup(sources.back().n, int(to));
        }
        cmd.push_back(app);
        for (gsize i = 1; i < g_variant_n_children(args.get()); ++i)
            cmd.push_back(bytes(at(args.get(), i).get()));
        std::vector<char *> argv;
        for (auto &arg : cmd)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        pid_t pid;
        int result = posix_spawn(&pid, cmd[0].c_str(), &actions.actions, &actions.attr, argv.data(), env);
        if (result)
            throw std::runtime_error(g_strerror(result));
        monitor(pid, owner, flags, std::move(read_end));
        g_print("Spawn app=%s pid=%d flags=%#x isolation=degraded\n", app.c_str(), pid, flags);
        return pid;
    }
    static void dispatch(GDBusConnection *, const char *sender, const char *, const char *, const char *method,
                         GVariant *params, GDBusMethodInvocation *call, gpointer data)
    {
        auto &self = *static_cast<Spawn *>(data);
        try {
            if (string(method) == "Spawn") {
                guint pid = self.spawn(sender, params, call);
                if (pid) {
                    g_dbus_method_invocation_return_value(call, g_variant_new("(u)", pid));
                    return;
                }
            } else {
                guint pid, sig;
                gboolean group;
                g_variant_get(params, "(uub)", &pid, &sig, &group);
                auto it = self.children.find(pid);
                if (it != self.children.end() && it->second.sender == sender) {
                    valid(sig > 0 && sig < NSIG, "Invalid signal");
                    check(!kill(group ? -int(pid) : int(pid), int(sig)), "Cannot signal child");
                    g_dbus_method_invocation_return_value(call, nullptr);
                    return;
                }
            }
            g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                                                       "Registered caller and owned child required");
        } catch (const std::invalid_argument &e) {
            g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.InvalidArgs", e.what());
        } catch (const std::exception &e) {
            g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.Failed", e.what());
        }
    }
    ~Spawn()
    {
        for (auto &[pid, c] : children) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
    }
};
} // namespace
int main(int argc, char **argv)
try {
    using namespace desk;
    check(argc >= 3, "Expected IDENTITIES APP=PROFILE or IDENTITIES --profile DIR");
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Session bus unavailable");
    g_dbus_connection_set_exit_on_close(bus.get(), false);
    Spawn service(bus.get(), argv[1]);
    for (int i = 2; i < argc; ++i) {
        string arg = argv[i];
        auto pos = arg.find('=');
        fs::path profile;
        if (arg == "--profile" && i + 1 < argc) {
            profile = argv[++i];
            service.profiles.push_back(profile);
        } else {
            check(pos != string::npos && app_id(arg.substr(0, pos)), "Invalid application");
            profile = arg.substr(pos + 1);
            service.apps[arg.substr(0, pos)] = profile;
        }
        check(profile.is_absolute() && fs::is_directory(profile / "flatpak"), "Invalid profile");
    }
    static const GDBusInterfaceVTable callbacks{
        Spawn::dispatch,
        +[](GDBusConnection *, const char *, const char *, const char *, const char *p, GError **, gpointer) {
            return g_variant_new_uint32(!strcmp(p, "version") ? 5 : 1);
        },
        nullptr,
        {nullptr}};
    std::unique_ptr<GDBusNodeInfo, decltype(&g_dbus_node_info_unref)> info(
        g_dbus_node_info_new_for_xml(xml, nullptr), g_dbus_node_info_unref);
    check(info && g_dbus_connection_register_object(bus.get(), path, info->interfaces[0], &callbacks, &service,
                                                    nullptr, nullptr),
          "Cannot register Spawn");
    g_dbus_connection_signal_subscribe(
        bus.get(), "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
        nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *params,
            gpointer data) {
            const char *n, *old, *now;
            g_variant_get(params, "(&s&s&s)", &n, &old, &now);
            if (!*now && !strcmp(n, old))
                for (auto &[pid, c] : static_cast<Spawn *>(data)->children)
                    if (c.sender == n && (c.flags & 16))
                        kill(-pid, SIGKILL);
        },
        &service, nullptr);
    Var result(g_dbus_connection_call_sync(bus.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                           "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", name, 4U),
                                           G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
               g_variant_unref);
    check(result && g_variant_get_uint32(at(result.get(), 0).get()) == 1, "Spawn service name in use");
    auto *loop = g_main_loop_new(nullptr, false);
    g_signal_connect(bus.get(), "closed", G_CALLBACK(+[](GDBusConnection *, gboolean, GError *, gpointer l) {
                         g_main_loop_quit(static_cast<GMainLoop *>(l));
                     }),
                     loop);
    for (auto sig : {SIGINT, SIGTERM})
        g_unix_signal_add(
            sig,
            +[](gpointer l) -> gboolean {
                g_main_loop_quit(static_cast<GMainLoop *>(l));
                return G_SOURCE_REMOVE;
            },
            loop);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    return 0;
} catch (const std::exception &e) {
    g_printerr("flatpak-compat-spawn: %s\n", e.what());
    return 1;
}
