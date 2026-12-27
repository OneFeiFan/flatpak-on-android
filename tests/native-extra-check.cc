// Run only inside tests/native-extra-check.sh's disposable X11 and D-Bus session.
#include "../src/native-documents.hh"
#include <sys/socket.h>
#include <functional>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
using namespace desk;
using Var = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
constexpr auto frontend = "org.freedesktop.portal.Desktop", desktop = "/org/freedesktop/portal/desktop",
               backend = "org.freedesktop.impl.portal.desktop.test";
#ifdef FPC_EIS_FIXTURE
#include "native-eis-check.hh"
constexpr auto app = "org.gnome.Calculator";
#else
constexpr auto app = "org.example.Extra";
#endif
constexpr auto capture = "org.freedesktop.impl.portal.InputCapture";
constexpr auto memory = "org.freedesktop.LowMemoryMonitor";
static const char *mock_xml = R"xml(<node>
<interface name="org.freedesktop.impl.portal.InputCapture">
<property name="version" type="u" access="read"/>
<property name="SupportedCapabilities" type="u" access="read"/>
<method name="CreateSession"><arg type="o"/><arg type="o"/><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="GetZones"><arg type="o"/><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="SetPointerBarriers"><arg type="o"/><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="aa{sv}"/><arg type="u"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="Enable"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="Disable"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="Release"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="u" direction="out"/><arg type="a{sv}" direction="out"/></method>
<method name="ConnectToEIS"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="h" direction="out"/></method>
<method name="MemoryWarning"/>
<method name="Offline"/>
</interface>
</node>)xml";
static void mock_call(GDBusConnection *bus, const char *sender, const char *, const char *, const char *name,
                      GVariant *p, GDBusMethodInvocation *call, gpointer)
{
    string method(name);
    if (method == "MemoryWarning") {
        g_dbus_connection_emit_signal(bus, nullptr, "/org/freedesktop/LowMemoryMonitor", memory,
                                      "LowMemoryWarning", g_variant_new("(y)", 100), nullptr);
        return g_dbus_method_invocation_return_value(call, nullptr);
    }
    if (method == "Offline") {
        g_dbus_method_invocation_return_value(call, nullptr);
        g_dbus_connection_flush_sync(bus, nullptr, nullptr);
        _exit(0);
    }
    bool request = method == "CreateSession" || method == "GetZones" || method == "SetPointerBarriers";
    const char *who, *id;
    g_variant_get_child(p, request ? 2 : 1, "&s", &who);
    g_variant_get_child(p, request ? 1 : 0, "&o", &id);
    if (strcmp(who, app))
        return g_dbus_method_invocation_return_dbus_error(call, "org.example.Error", "App mismatch");
    if (method == "ConnectToEIS") {
#ifdef FPC_EIS_FIXTURE
        Fd fd(test_sender().connect());
#else
        // No input devices. The marker only verifies that the exact FD was forwarded.
        int pair[2];
        g_assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        Fd fd(pair[0]), peer(pair[1]);
        g_assert(write(peer.n, "T", 1) == 1);
#endif
        Obj<GUnixFDList> list(g_unix_fd_list_new(), g_object_unref);
        int index = g_unix_fd_list_append(list.get(), fd.n, nullptr);
        return g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", index),
                                                                       list.get());
    }
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    if (method == "CreateSession")
        g_variant_builder_add(&b, "{sv}", "capabilities", g_variant_new_uint32(2));
    if (method == "GetZones") {
        g_variant_builder_add(&b, "{sv}", "zone_set", g_variant_new_uint32(34));
        g_variant_builder_add(&b, "{sv}", "zones", g_variant_new("a(uuii)", nullptr));
    }
    if (method == "SetPointerBarriers")
        g_variant_builder_add(&b, "{sv}", "failed_barriers", g_variant_new("au", nullptr));
#ifdef FPC_EIS_FIXTURE
    if (method == "Enable")
        test_sender().enabled = true;
    if (method == "Disable")
        g_timeout_add(220, +[](gpointer) -> gboolean { _exit(0); }, nullptr);
#endif
    if (method == "Enable")
        g_dbus_connection_emit_signal(bus, sender, desktop, capture, "Activated",
                                      g_variant_new("(oa{sv})", id, nullptr), nullptr);
    g_dbus_method_invocation_return_value(call, g_variant_new("(ua{sv})", 0, &b));
}
static void serve(GDBusConnection *bus, bool incomplete)
{
    static const GDBusInterfaceVTable callbacks{
        mock_call,
        [](GDBusConnection *, const char *, const char *, const char *, const char *name, GError **, gpointer) {
            return g_variant_new_uint32(strcmp(name, "version") ? 3 : 1);
        },
        nullptr,
        {}};
    string xml(mock_xml);
    if (incomplete)
        xml.replace(xml.find("ConnectToEIS"), 12, "MissingEIS");
    auto *info = g_dbus_node_info_new_for_xml(xml.c_str(), nullptr);
    check(info && g_dbus_connection_register_object(bus, desktop, info->interfaces[0], &callbacks, nullptr,
                                                    nullptr, nullptr),
          "Mock registration failed");
    for (const char *service : {memory, backend}) {
#ifdef FPC_EIS_FIXTURE
        if (service == memory)
            continue;
#endif
        Var owner(g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "RequestName",
                                              g_variant_new("(su)", service, 4U), G_VARIANT_TYPE("(u)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr),
                  g_variant_unref);
        check(bool(owner), "Mock name registration failed");
    }
    while (true)
        g_main_context_iteration(nullptr, true);
}

static Var response(nullptr, g_variant_unref);
static bool activated, closed, low_memory;
static void await(const std::function<bool()> &done)
{
    auto end = g_get_monotonic_time() + 6000000;
    while (!done()) {
        check(g_get_monotonic_time() < end, "Timed out");
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(5000);
    }
}
int main(int argc, char **argv)
try {
    check(argc == 2 && g_getenv("FPC_EXTRA_TEST") && g_getenv("DBUS_SESSION_BUS_ADDRESS"),
          "Use isolated test runner");
    fs::path work = g_getenv("FPC_EXTRA_TEST");
    if (g_str_has_prefix(argv[1], "mailto:")) {
        save(work / "draft", argv[1]);
        return 0;
    }
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing session bus");
    if (!strcmp(argv[1], "--backend") || !strcmp(argv[1], "--no-eis"))
        serve(bus.get(), !strcmp(argv[1], "--no-eis"));
#ifdef FPC_EIS_FIXTURE
    check(!strcmp(argv[1], "--input-only") && fs::exists("/.flatpak-info") && getuid() != 0, "Expected Flatpak");
#else
    auto identity_path = identity(bus.get(), work / "identities", g_dbus_connection_get_unique_name(bus.get()));
    save(identity_path, app);
    if (!strcmp(argv[1], "--app-backend"))
        serve(bus.get(), false);
#endif
    g_dbus_connection_signal_subscribe(
        bus.get(), frontend, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *sig, GVariant *args,
           gpointer) {
            if (!strcmp(sig, "Response"))
                response.reset(g_variant_ref(args));
            if (!strcmp(sig, "LowMemoryWarning")) {
                guint8 level = 0;
                g_variant_get(args, "(y)", &level);
                low_memory = level == 100;
            }
            if (!strcmp(sig, "Activated"))
                activated = true;
            if (!strcmp(sig, "Closed"))
                closed = true;
        },
        nullptr, nullptr);
    auto mock = [&](const char *method) {
        Var r(g_dbus_connection_call_sync(bus.get(), backend, desktop, capture, method, nullptr, nullptr,
                                          G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
              g_variant_unref);
        check(bool(r), "Mock control failed");
    };
    auto invoke = [&](const char *iface, const char *method, GVariant *params, GUnixFDList *fds = nullptr,
                      bool reject = false, GUnixFDList **out = nullptr, GDBusConnection *client = nullptr) {
        GError *err = nullptr;
        Var r(g_dbus_connection_call_with_unix_fd_list_sync(client ? client : bus.get(), frontend, desktop,
                                                            (string("org.freedesktop.portal.") + iface).c_str(),
                                                            method, params, nullptr, G_DBUS_CALL_FLAGS_NONE, 4000,
                                                            fds, out, nullptr, &err),
              g_variant_unref);
        if (!reject)
            success(err);
        else {
            check(!r && err && g_dbus_error_is_remote_error(err), string("Expected rejection: ") + method);
            g_error_free(err);
        }
        return r;
    };
    auto ask = [&](const char *iface, const char *method, GVariant *params, guint expected = 0,
                   GUnixFDList *fds = nullptr) {
        response.reset();
        auto r = invoke(iface, method, params, fds);
        check(r && g_variant_is_of_type(r.get(), G_VARIANT_TYPE("(o)")), "Invalid request");
        await([] { return bool(response); });
        guint code;
        g_variant_get_child(response.get(), 0, "u", &code);
        check(code == expected, string("Unexpected response for ") + method + " " + std::to_string(code));
        return Var(g_variant_get_child_value(response.get(), 1), g_variant_unref);
    };
    if (strcmp(argv[1], "--input-only")) {
        mock("MemoryWarning");
        await([] { return low_memory; });
        g_print("memory_signal=pass\n");
        auto empty = []() { return g_variant_new("(sa{sv})", "", nullptr); };
        auto account = ask("Account", "GetUserInformation", empty());
        const char *id, *name, *avatar;
        check(g_variant_lookup(account.get(), "id", "&s", &id) && !strcmp(id, g_get_user_name()) &&
                  g_variant_lookup(account.get(), "name", "&s", &name) && *name &&
                  g_variant_lookup(account.get(), "image", "&s", &avatar) && !*avatar,
              "Unexpected account fields");
        auto denied = ask("Account", "GetUserInformation", empty(), 1);
        check(!g_variant_n_children(denied.get()), "Denied account data leaked");
        g_print("account_allow_cancel=pass\n");
        auto mail = [&](const char *address) {
            GVariantBuilder opts, handles;
            g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_init(&handles, G_VARIANT_TYPE("ah"));
            g_variant_builder_add(&handles, "h", 0);
            g_variant_builder_add(&opts, "{sv}", "attachment_fds", g_variant_builder_end(&handles));
            g_variant_builder_add(&opts, "{sv}", "address", g_variant_new_string(address));
            g_variant_builder_add(&opts, "{sv}", "subject", g_variant_new_string("test & more"));
            g_variant_builder_add(&opts, "{sv}", "body", g_variant_new_string("line\nanother"));
            return g_variant_new("(sa{sv})", "", &opts);
        };
        invoke("Email", "ComposeEmail", mail("mail@example.org\nBcc:a@example.org"), nullptr, true);
        Obj<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        save(work / "note.txt", "note body");
        Fd note(open((work / "note.txt").c_str(), O_RDONLY));
        g_unix_fd_list_append(fds.get(), note.n, nullptr);
        ask("Email", "ComposeEmail", mail("mock@example.org"), 0, fds.get());
        await([&] { return fs::exists(work / "draft"); });
        std::ifstream draft(work / "draft");
        string uri;
        std::getline(draft, uri);
        check(uri.find(
                  "mailto:mock@example.org?subject=test%20%26%20more&body=line%0Aanother&attachment=file%3A") == 0,
              "Draft escaping failed");
        auto attachment = take(g_uri_unescape_string(uri.substr(uri.find("attachment=") + 11).c_str(), nullptr));
        fs::path copy = take(g_filename_from_uri(attachment.c_str(), nullptr, nullptr));
        check(within(copy, work / "run") && fs::file_size(copy) == 9, "Missing private attachment copy");
        g_print("email_mock_handler_attachment_injection=pass\n");

        invoke("Wallpaper", "SetWallpaperURI", g_variant_new("(ssa{sv})", "", "file:///etc/passwd", nullptr),
               nullptr, true);
        Obj<GdkPixbuf> image(gdk_pixbuf_new(GDK_COLORSPACE_RGB, false, 8, 2, 2), g_object_unref);
        gdk_pixbuf_fill(image.get(), 0x104fa0ff);
        auto source = work / "wall.png";
        check(gdk_pixbuf_save(image.get(), source.c_str(), "png", nullptr, nullptr), "PNG fixture");
        Obj<GUnixFDList> wall(g_unix_fd_list_new(), g_object_unref);
        Fd png(open(source.c_str(), O_RDONLY));
        g_unix_fd_list_append(wall.get(), png.n, nullptr);
        ask("Wallpaper", "SetWallpaperFile", g_variant_new("(sha{sv})", "", 0, nullptr), 0, wall.get());
        check(fs::file_size(work / "permission-data/flatpak-compat-wallpaper") == fs::file_size(source),
              "No saved wallpaper");
        auto *display = XOpenDisplay(nullptr);
        check(display, "No isolated X11 display");
        auto *pixel = XGetImage(display, DefaultRootWindow(display), 0, 0, 1, 1, AllPlanes, ZPixmap);
        check(pixel && XGetPixel(pixel, 0, 0) == 0x104fa0, "Root background not set");
        XDestroyImage(pixel);
        XCloseDisplay(display);
        g_print("wallpaper_fd_pixel_local_uri_rejected=pass\n");
    }
    auto grant = []() {
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&options, "{sv}", "capabilities", g_variant_new_uint32(2));
        return g_variant_new("(sa{sv})", "", &options);
    };
    ask("InputCapture", "CreateSession", grant(), 1);
    auto accepted = ask("InputCapture", "CreateSession", grant());
    const char *key;
    guint caps;
    check(g_variant_lookup(accepted.get(), "session_handle", "&o", &key) &&
              g_variant_lookup(accepted.get(), "capabilities", "u", &caps) && caps == 2,
          "Invalid capture result");
    auto args = [&] { return g_variant_new("(oa{sv})", key, nullptr); };
    Obj<GDBusConnection> other(g_dbus_connection_new_for_address_sync(
                                   g_getenv("DBUS_SESSION_BUS_ADDRESS"),
                                   GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                                   nullptr, nullptr, nullptr),
                               g_object_unref);
    check(bool(other), "Missing second connection");
    invoke("InputCapture", "GetZones", args(), nullptr, true, nullptr, other.get());
    invoke("InputCapture", "Enable", args(), nullptr, true);
    GUnixFDList *out = nullptr;
    auto socket = invoke("InputCapture", "ConnectToEIS", args(), nullptr, false, &out);
    Obj<GUnixFDList> sockets(out, g_object_unref);
    gint index;
    g_variant_get(socket.get(), "(h)", &index);
    Fd fd(g_unix_fd_list_get(out, index, nullptr));
#ifndef FPC_EIS_FIXTURE
    char marker;
    check(read(fd.n, &marker, 1) == 1 && marker == 'T', "Unexpected EIS test socket");
#endif
    invoke("InputCapture", "ConnectToEIS", args(), nullptr, true);
    auto zones = ask("InputCapture", "GetZones", args());
    guint zone;
    check(g_variant_lookup(zones.get(), "zone_set", "u", &zone) && zone == 34, "Zone set missing");
    ask("InputCapture", "SetPointerBarriers", g_variant_new("(oa{sv}aa{sv}u)", key, nullptr, nullptr, zone));
    invoke("InputCapture", "Enable", args());
    await([] { return activated; });
#ifdef FPC_EIS_FIXTURE
    read_test_motion(fd.n);
#endif
    invoke("InputCapture", "Release", args());
    invoke("InputCapture", "Disable", args());
#ifndef FPC_EIS_FIXTURE
    mock("Offline");
#endif
    await([] { return closed; });
    invoke("InputCapture", "GetZones", args(), nullptr, true);
    g_print("input_capture_v1_cancel_owner_fd_zones_release_offline=pass\n");
    return 0;
} catch (const std::exception &e) {
    g_printerr("Extra portal test: %s\n", e.what());
    return 1;
}
