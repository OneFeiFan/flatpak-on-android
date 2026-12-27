#include "../src/native-documents.hh"
#include <iostream>

using namespace desk;
using Reply = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
constexpr auto portal = "org.freedesktop.portal.Desktop";
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto store = "org.freedesktop.impl.portal.PermissionStore";
constexpr auto store_path = "/org/freedesktop/impl/portal/PermissionStore";
static guint code = 99;
static gboolean allowed = false, enabled = false;
static void wait_response()
{
    auto end = g_get_monotonic_time() + 2500000;
    while (code == 99 && g_get_monotonic_time() < end) {
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(10000);
    }
    check(code == 0, "Missing or failed portal response");
    code = 99;
}
int main(int argc, char **argv)
try {
    check(argc == 2, "Expected WORK");
    fs::path work = argv[1];
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing bus");
    g_dbus_connection_signal_subscribe(
        bus.get(), portal, "org.freedesktop.portal.Request", "Response", nullptr, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *params, gpointer) {
            g_variant_get_child(params, 0, "u", &code);
            Reply d(g_variant_get_child_value(params, 1), g_variant_unref);
            g_variant_lookup(d.get(), "background", "b", &allowed);
            g_variant_lookup(d.get(), "autostart", "b", &enabled);
        },
        nullptr, nullptr);
    auto call = [&](const char *iface, const char *method, GVariant *params, int fd = -1,
                    const char *error = nullptr) {
        GError *e = nullptr;
        Obj<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        if (fd >= 0)
            check(g_unix_fd_list_append(fds.get(), fd, nullptr) == 0, "Invalid descriptor");
        bool perm = string(iface) == store;
        Reply r(g_dbus_connection_call_with_unix_fd_list_sync(
                    bus.get(), perm ? store : portal, perm ? store_path : path, iface, method, params, nullptr,
                    G_DBUS_CALL_FLAGS_NONE, 6000, fd < 0 ? nullptr : fds.get(), nullptr, nullptr, &e),
                g_variant_unref);
        if (!error)
            success(e);
        else {
            check(e && take(g_dbus_error_get_remote_error(e)) == error, "Unexpected D-Bus result");
            g_error_free(e);
        }
    };
    auto id = identity(bus.get(), work / "identities", g_dbus_connection_get_unique_name(bus.get()));
    string app = "org.example.NativeEditor";
    check(!id.empty(), "Missing process ID");
    constexpr auto bg = "org.freedesktop.portal.Background";
    auto request = [&](const char *error = nullptr) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&opts, "{sv}", "autostart", g_variant_new_boolean(true));
        g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string("startup"));
        call(bg, "RequestBackground", g_variant_new("(sa{sv})", "", &opts), -1, error);
        if (!error)
            wait_response();
    };
    request("org.freedesktop.portal.Error.NotAllowed");
    save(id, app);
    save(id.string() + ".flatpak-info", "[Application]\nname=" + app + "\n[Instance]\napp-path=" + work.string() +
                                            "/profile/flatpak/app/" + app + "/current/active/files\n");
    auto set = [&](const char *table, const char *key, const char *value) {
        const char *v[] = {value, nullptr};
        call(store, "SetPermission", g_variant_new("(sbss^as)", table, true, key, app.c_str(), v));
    };
    auto dest = startup_path(work, app);
    save(dest, "{\"enabled\":false,\"source\":\"user\",\"commandline\":[],\"dbus\":false,\"profile\":\"" +
                   work.string() + "/profile\"}");
    set("background", "background", "yes");
    request();
    check(allowed && !enabled && !flag(load(dest), "enabled"), "Application changed user startup choice");
    set("background", "background", "no");
    request();
    check(!allowed && !enabled, "Background permission ignored");
    std::cout << "background_permission_user_override=pass\n";
    auto secret = [&]() {
        int pair[2];
        check(!pipe(pair), "No pipe");
        Fd in(pair[0]), out(pair[1]);
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string("secret"));
        call("org.freedesktop.portal.Secret", "RetrieveSecret", g_variant_new("(ha{sv})", 0, &opts), out.n);
        wait_response();
        char buf[32];
        check(read(in.n, buf, sizeof(buf)) == 32, "Secret length");
        return string(buf, sizeof(buf));
    };
    auto first = secret();
    check(first == secret(), "Secret changed");
    save(id, "org.example.Other");
    check(first != secret(), "Shared app secret");
    save(id, app);
    std::cout << "secret_stability_and_separation=pass\n";
    constexpr auto notif = "org.freedesktop.portal.Notification";
    auto notify = [&]() {
        GVariantBuilder d;
        g_variant_builder_init(&d, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&d, "{sv}", "title", g_variant_new_string("Native portal check"));
        call(notif, "AddNotification", g_variant_new("(sa{sv})", "probe", &d));
    };
    set("notifications", "notification", "no");
    notify();
    check(fs::is_empty(work / "audio"), "Denied notification played");
    set("notifications", "notification", "yes");
    notify();
    notify();
    check(std::distance(fs::directory_iterator(work / "audio"), fs::directory_iterator{}) == 1,
          "Notification audio queue mismatch");
    call(notif, "RemoveNotification", g_variant_new("(s)", "probe"));
    std::cout << "notification_denial_replace_close=pass\n";
    call("org.freedesktop.portal.Print", "Print", g_variant_new("(ssha{sv})", "", "print", 0, nullptr), -1,
         "org.freedesktop.portal.Error.InvalidArgument");
    std::cout << "print_invalid_fd=pass\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
