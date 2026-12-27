// Synthetic host on its own private bus. There is no connection to the
// machine's live host services, scheduler or location hardware.
#include "../src/native-documents.hh"
#include <sys/wait.h>
#include <sys/syscall.h>
#include <cmath>
using namespace desk;
using Var = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
constexpr auto portal = "org.freedesktop.portal.Desktop", desktop = "/org/freedesktop/portal/desktop";
constexpr auto loc = "org.freedesktop.portal.Location", gm = "org.freedesktop.portal.GameMode",
               rt = "org.freedesktop.portal.Realtime";
constexpr auto props = "org.freedesktop.DBus.Properties", geo = "org.freedesktop.GeoClue2";
constexpr auto game = "com.feralinteractive.GameMode", kit = "org.freedesktop.RealtimeKit1";
constexpr auto manager = "/org/freedesktop/GeoClue2/Manager", client = "/org/freedesktop/GeoClue2/Client/9",
               fix = "/org/freedesktop/GeoClue2/Location/77", geo_client = "org.freedesktop.GeoClue2.Client";
static fs::path work;
static int target = 0, requester = 0, rt_calls = 0;
static bool active = false;
static guint accuracy = 0, distance = 0, seconds = 0;
static double latitude = 12.321;
static std::string mock_desktop;
static const char *mock_xml = R"xml(<node>
<interface name="org.freedesktop.RealtimeKit1">
<property name="MaxRealtimePriority" type="i" access="read"/>
<property name="MinNiceLevel" type="i" access="read"/>
<property name="RTTimeUSecMax" type="x" access="read"/>
<method name="MakeThreadRealtimeWithPID"><arg type="t"/><arg type="t"/><arg type="u"/></method>
<method name="MakeThreadHighPriorityWithPID"><arg type="t"/><arg type="t"/><arg type="i"/></method>
</interface>
<interface name="com.feralinteractive.GameMode">
<property name="ClientCount" type="i" access="read"/>
<method name="RegisterGame"><arg type="i"/><arg type="i" direction="out"/></method>
<method name="UnregisterGame"><arg type="i"/><arg type="i" direction="out"/></method>
<method name="QueryStatus"><arg type="i"/><arg type="i" direction="out"/></method>
<method name="RegisterGameByPID"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
<method name="UnregisterGameByPID"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
<method name="QueryStatusByPID"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
</interface>
<interface name="org.freedesktop.GeoClue2.Manager">
<property name="AvailableAccuracyLevel" type="u" access="read"/>
<method name="CreateClient"><arg type="o" direction="out"/></method>
<method name="DeleteClient"><arg type="o"/></method>
<method name="Move"><arg type="d"/></method>
<method name="Offline"/>
</interface>
<interface name="org.freedesktop.GeoClue2.Client">
<property name="DesktopId" type="s" access="readwrite"/>
<property name="RequestedAccuracyLevel" type="u" access="readwrite"/>
<property name="DistanceThreshold" type="u" access="readwrite"/>
<property name="TimeThreshold" type="u" access="readwrite"/>
<property name="Active" type="b" access="read"/>
<method name="Start"/><method name="Stop"/>
<signal name="LocationUpdated"><arg type="o"/><arg type="o"/></signal>
</interface>
<interface name="org.freedesktop.GeoClue2.Location">
<property name="Latitude" type="d" access="read"/>
<property name="Longitude" type="d" access="read"/>
<property name="Accuracy" type="d" access="read"/>
<property name="Altitude" type="d" access="read"/>
<property name="Timestamp" type="(tt)" access="read"/>
</interface></node>)xml";

static void mock_call(GDBusConnection *bus, const char *, const char *path, const char *iface, const char *method,
                      GVariant *args, GDBusMethodInvocation *call, gpointer)
{
    std::string m = method;
    if (!strcmp(iface, kit)) {
        guint64 pid, tid;
        g_variant_get_child(args, 0, "t", &pid);
        g_variant_get_child(args, 1, "t", &tid);
        if (pid != tid || ++rt_calls > 2)
            return g_dbus_method_invocation_return_dbus_error(call, "org.example.Refused", "Synthetic refusal");
        save(work / "rt", std::to_string(rt_calls));
    } else if (!strcmp(iface, game)) {
        gint p, q;
        if (m.find("ByPID") != m.npos)
            g_variant_get(args, "(ii)", &q, &p);
        else {
            g_variant_get(args, "(i)", &p);
            q = p;
        }
        gint result = -1;
        if (m.find("Register") == 0) {
            if (!target) {
                target = p;
                requester = q;
                save(work / "registration", std::to_string(p));
                result = 0;
            }
        } else if (m.find("Unregister") == 0) {
            if (target == p && requester == q) {
                requester = target = 0;
                save(work / ("release-" + std::to_string(p)), "released");
                result = 0;
            }
        } else
            result = !target ? 0 : (target == p ? 2 : 1);
        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&changed, "{sv}", "ClientCount", g_variant_new_int32(target ? 1 : 0));
        g_dbus_connection_emit_signal(bus, nullptr, path, props, "PropertiesChanged",
                                      g_variant_new("(sa{sv}as)", game, &changed, nullptr), nullptr);
        return g_dbus_method_invocation_return_value(call, g_variant_new("(i)", result));
    } else if (m == "CreateClient") {
        save(work / "created", "1");
        return g_dbus_method_invocation_return_value(call, g_variant_new("(o)", client));
    } else if (m == "Start" || m == "Move") {
        if (m == "Start") {
            if (accuracy != 4 || distance != 1000 || seconds != 1 || mock_desktop != "org.example.Simulation")
                return g_dbus_method_invocation_return_dbus_error(call, "org.example.Refused",
                                                                  "Bad location options");
            active = true;
        } else
            g_variant_get(args, "(d)", &latitude);
        g_dbus_connection_emit_signal(bus, nullptr, client, geo_client, "LocationUpdated",
                                      g_variant_new("(oo)", "/", fix), nullptr);
    } else if (m == "Stop") {
        active = false;
        save(work / "stopped", "1");
    } else if (m == "DeleteClient")
        save(work / "deleted", "1");
    else if (m == "Offline") {
        g_dbus_method_invocation_return_value(call, nullptr);
        g_dbus_connection_flush_sync(bus, nullptr, nullptr);
        _exit(0);
    }
    g_dbus_method_invocation_return_value(call, nullptr);
}
static GVariant *property(GDBusConnection *, const char *, const char *, const char *, const char *key, GError **,
                          gpointer)
{
    string k(key);
    if (k == "MaxRealtimePriority")
        return g_variant_new_int32(6);
    if (k == "MinNiceLevel")
        return g_variant_new_int32(-5);
    if (k == "RTTimeUSecMax")
        return g_variant_new_int64(123456);
    if (k == "ClientCount")
        return g_variant_new_int32(target ? 1 : 0);
    if (k == "AvailableAccuracyLevel")
        return g_variant_new_uint32(8);
    if (k == "Active")
        return g_variant_new_boolean(active);
    if (k == "DesktopId")
        return g_variant_new_string(mock_desktop.c_str());
    if (k == "Latitude")
        return g_variant_new_double(latitude);
    if (k == "Longitude")
        return g_variant_new_double(34.569);
    if (k == "Accuracy")
        return g_variant_new_double(2.);
    if (k == "Altitude")
        return g_variant_new_double(124.);
    if (k == "Timestamp")
        return g_variant_new("(tt)", guint64(10000), guint64(300));
    return g_variant_new_uint32(0);
}
static gboolean setprop(GDBusConnection *, const char *, const char *, const char *, const char *key, GVariant *v,
                        GError **, gpointer)
{
    string k(key);
    if (k == "RequestedAccuracyLevel")
        accuracy = g_variant_get_uint32(v);
    if (k == "DistanceThreshold")
        distance = g_variant_get_uint32(v);
    if (k == "TimeThreshold")
        seconds = g_variant_get_uint32(v);
    if (k == "DesktopId")
        mock_desktop = g_variant_get_string(v, nullptr);
    return true;
}
static void serve(GDBusConnection *bus)
{
    static const GDBusInterfaceVTable callbacks{mock_call, property, setprop, {}};
    auto *info = g_dbus_node_info_new_for_xml(mock_xml, nullptr);
    int i = 0;
    for (auto *path : {"/org/freedesktop/RealtimeKit1", "/com/feralinteractive/GameMode", manager, client, fix}) {
        check(info && g_dbus_connection_register_object(bus, path, info->interfaces[i++], &callbacks, nullptr,
                                                        nullptr, nullptr),
              "Mock export failed");
    }
    for (auto name : {game, kit, geo}) {
        Var r(g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                          "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", name, 4U),
                                          nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr),
              g_variant_unref);
        check(bool(r), "Mock name unavailable");
    }
    save(work / "ready", "yes");
    while (true)
        g_main_context_iteration(nullptr, true);
}

static Var response(nullptr, g_variant_unref), location(nullptr, g_variant_unref);
static int updates = 0, leaks = 0;
static void drive(int ms)
{
    auto end = g_get_monotonic_time() + ms * 1000;
    while (g_get_monotonic_time() < end) {
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(4000);
    }
}
template <typename Test> static void wait_for(Test success, const string &why)
{
    auto end = g_get_monotonic_time() + 6000000;
    while (!success()) {
        check(g_get_monotonic_time() < end, why);
        drive(10);
    }
}
static Obj<GDBusConnection> connect(const string &address)
{
    return {g_dbus_connection_new_for_address_sync(
                address.c_str(),
                GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                     G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr, nullptr, nullptr),
            g_object_unref};
}
struct TestChild {
    pid_t pid = -1;
    TestChild()
    {
        int pipefd[2];
        check(!pipe(pipefd), "Child pipe");
        pid = fork();
        if (!pid) {
            close(pipefd[1]);
            char c;
            if (read(pipefd[0], &c, 1) < 0)
                _exit(2);
            _exit(0);
        }
        close(pipefd[0]);
        out = pipefd[1];
        check(pid > 0, "Child fork failed");
    }
    int out = -1;
    void finish()
    {
        if (pid > 0) {
            close(out);
            waitpid(pid, nullptr, 0);
            pid = -1;
        }
    }
    ~TestChild() { finish(); }
};
static string read_file(const fs::path &path)
{
    std::ifstream in(path);
    string value;
    in >> value;
    return value;
}
int main(int argc, char **argv)
try {
    check(argc == 2 && g_getenv("FPC_HOST_CHECK"), "Run in the isolated native-host test");
    work = g_getenv("FPC_HOST_CHECK");
    auto mock = connect("unix:path=" + (work / "host.sock").string());
    check(bool(mock), "Private mock bus inaccessible");
    if (!strcmp(argv[1], "--mock"))
        serve(mock.get());
    auto bus = connect(g_getenv("DBUS_SESSION_BUS_ADDRESS")),
         other = connect(g_getenv("DBUS_SESSION_BUS_ADDRESS"));
    check(bus && other, "No client bus");
    auto own = identity(bus.get(), work / "ids", g_dbus_connection_get_unique_name(bus.get()));
    auto root = work / "ids/applications" / own.filename();
    string info = "[Application]\nname=org.example.Simulation\n[Instance]\ninstance-id=12345\n";
    save(own, "org.example.Simulation");
    save(own.string() + ".flatpak-info", info);
    save(root, "org.example.Simulation");
    save(root.string() + ".flatpak-info", info);
    auto call = [&](const char *iface, const char *method, GVariant *args, bool reject = false,
                    GDBusConnection *peer = nullptr, const char *at = desktop, GUnixFDList *fds = nullptr) {
        GError *error = nullptr;
        Var reply(g_dbus_connection_call_with_unix_fd_list_sync(peer ? peer : bus.get(), portal, at, iface, method,
                                                                args, nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, fds,
                                                                nullptr, nullptr, &error),
                  g_variant_unref);
        if (reject) {
            check(!reply && error && g_dbus_error_is_remote_error(error), string("Not denied: ") + method);
            g_error_free(error);
        } else
            success(error);
        return reply;
    };
    auto get = [&](const char *iface, const char *name) {
        auto r = call(props, "Get", g_variant_new("(ss)", iface, name));
        GVariant *value;
        g_variant_get(r.get(), "(v)", &value);
        return Var(value, g_variant_unref);
    };
    auto control = [&](const char *method, GVariant *args = nullptr) {
        Var r(g_dbus_connection_call_sync(mock.get(), geo, manager, "org.freedesktop.GeoClue2.Manager", method,
                                          args, nullptr, G_DBUS_CALL_FLAGS_NONE, 4000, nullptr, nullptr),
              g_variant_unref);
        check(bool(r), "Mock control failed");
    };
    auto pid = getpid();
    check(g_variant_get_int32(get(rt, "MaxRealtimePriority").get()) == 6 &&
              g_variant_get_int32(get(rt, "MinNiceLevel").get()) == -5 &&
              g_variant_get_int64(get(rt, "RTTimeUSecMax").get()) == 123456,
          "RealtimeKit limits");
    auto sched = [&](pid_t target, pid_t tid, guint priority, bool reject) {
        call(rt, "MakeThreadRealtimeWithPID", g_variant_new("(ttu)", guint64(target), guint64(tid), priority),
             reject);
    };
    sched(pid, pid, 7, true);
    sched(getppid(), getppid(), 2, true);
    sched(pid, getppid(), 2, true);
    save(root.string() + ".flatpak-info", info.substr(0, info.size() - 6) + "76543\n");
    sched(pid, pid, 2, true);
    save(root.string() + ".flatpak-info", info);
    check(!fs::exists(work / "rt"), "Unauthorized scheduling forwarded");
    sched(pid, pid, 5, false);
    call(rt, "MakeThreadHighPriorityWithPID", g_variant_new("(tti)", guint64(pid), guint64(pid), -4));
    check(read_file(work / "rt") == "2", "Scheduling reply missing");
    sched(pid, pid, 5, true);
    g_print("realtime_mock_limits_thread_instance_refusal=pass\n");
    if (!strcmp(argv[1], "--realtime-only"))
        return 0;
    auto result = [&](const char *method, GVariant *args, int expected, GUnixFDList *fds = nullptr) {
        auto v = call(gm, method, args, false, nullptr, desktop, fds);
        gint status;
        g_variant_get(v.get(), "(i)", &status);
        check(status == expected, string("Wrong result: ") + method);
    };
    call(gm, "RegisterGame", g_variant_new("(i)", getppid()), true);
    call(gm, "RegisterGameByPid", g_variant_new("(ii)", pid, getppid()), true);
    result("RegisterGame", g_variant_new("(i)", pid), 0);
    result("RegisterGame", g_variant_new("(i)", pid), -1);
    result("QueryStatus", g_variant_new("(i)", pid), 2);
    check(g_variant_get_boolean(get(gm, "Active").get()), "GameMode not active");
#ifdef SYS_pidfd_open
    int raw = syscall(SYS_pidfd_open, pid, 0U);
    if (raw >= 0) {
        Fd fd(raw);
        Obj<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        int index = g_unix_fd_list_append(fds.get(), fd.n, nullptr);
        result("QueryStatusByPIDFd", g_variant_new("(hh)", index, index), 2, fds.get());
        g_print("game_pidfd=pass\n");
    }
#endif
    result("UnregisterGame", g_variant_new("(i)", pid), 0);
    TestChild child;
    int target = child.pid;
    result("RegisterGameByPid", g_variant_new("(ii)", target, pid), 0);
    check(read_file(work / "registration") == std::to_string(target), "ByPID argument order");
    child.finish();
    wait_for([&] { return fs::exists(work / ("release-" + std::to_string(target))); },
             "Dead process was not unregistered");
    g_print("game_mock_duplicate_status_exit_release=pass\n");
    for (auto *peer : {bus.get(), other.get()})
        g_dbus_connection_signal_subscribe(
            peer, portal, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection *, const char *, const char *, const char *, const char *sig, GVariant *args,
               gpointer observer) {
                if (!strcmp(sig, "Response"))
                    response.reset(g_variant_ref(args));
                if (!strcmp(sig, "LocationUpdated")) {
                    if (observer) {
                        ++leaks;
                        return;
                    }
                    ++updates;
                    location.reset(g_variant_get_child_value(args, 1));
                }
            },
            peer == other.get() ? &leaks : nullptr, nullptr);
    auto create = [&] {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "distance-threshold", g_variant_new_uint32(1000));
        g_variant_builder_add(&b, "{sv}", "time-threshold", g_variant_new_uint32(1));
        auto r = call(loc, "CreateSession", g_variant_new("(a{sv})", &b));
        const char *key;
        g_variant_get(r.get(), "(&o)", &key);
        return string(key);
    };
    auto start = [&](const string &key, guint status) {
        response.reset();
        call(loc, "Start", g_variant_new("(osa{sv})", key.c_str(), "", nullptr));
        wait_for([] { return bool(response); }, "No location response");
        guint code;
        g_variant_get_child(response.get(), 0, "u", &code);
        check(code == status, "Location status mismatch");
    };
    start(create(), 1);
    check(!fs::exists(work / "created"), "Denied access created a client");
    auto key = create();
    call(loc, "Start", g_variant_new("(osa{sv})", key.c_str(), "", nullptr), true, other.get());
    start(key, 0);
    call(loc, "Start", g_variant_new("(osa{sv})", key.c_str(), "", nullptr), true);
    wait_for([] { return updates == 1; }, "Missing first location");
    double lat, lon, err;
    check(g_variant_lookup(location.get(), "Latitude", "d", &lat) && std::abs(lat - 12.3) < 1e-8 &&
              g_variant_lookup(location.get(), "Longitude", "d", &lon) && std::abs(lon - 34.6) < 1e-8 &&
              g_variant_lookup(location.get(), "Accuracy", "d", &err) && err >= 11000 &&
              !g_variant_lookup(location.get(), "Altitude", "d", &err),
          "Precision leak");
    control("Move", g_variant_new("(d)", 13.5));
    drive(120);
    check(updates == 1, "Time filter failed");
    drive(1000);
    control("Move", g_variant_new("(d)", 12.324));
    drive(120);
    check(updates == 1, "Distance filter failed");
    control("Move", g_variant_new("(d)", 13.5));
    wait_for([] { return updates == 2; }, "Location update blocked");
    call("org.freedesktop.portal.Session", "Close", nullptr, true, other.get(), key.c_str());
    call("org.freedesktop.portal.Session", "Close", nullptr, false, nullptr, key.c_str());
    wait_for([&] { return fs::exists(work / "deleted") && fs::exists(work / "stopped"); }, "GeoClue client leak");
    control("Move", g_variant_new("(d)", 14.5));
    drive(150);
    check(!leaks && updates == 2, "Location broadcast or revocation failed");
    g_print("location_mock_deny_precision_thresholds_owner_revoke=pass\n");
    control("Offline");
    drive(250);
    auto names = call("org.freedesktop.DBus.Introspectable", "Introspect", nullptr);
    const char *xml;
    g_variant_get(names.get(), "(&s)", &xml);
    check(!strstr(xml, loc) && !strstr(xml, rt) && !strstr(xml, gm) &&
              strstr(xml, "org.freedesktop.portal.Settings"),
          "Offline cleanup");
    g_print("host_gone_other_portals_available=pass\n");
    return 0;
} catch (const std::exception &e) {
    g_printerr("Host portal test: %s\n", e.what());
    return 1;
}
