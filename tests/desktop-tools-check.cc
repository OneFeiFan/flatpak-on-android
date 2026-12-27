#include "../src/native-documents.hh"
using namespace desk;
constexpr auto portal = "org.freedesktop.portal.Desktop", path = "/org/freedesktop/portal/desktop";
using Var = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
static Var response(nullptr, g_variant_unref);
static bool activated;
static void wait_for(bool key = false)
{
    auto deadline = g_get_monotonic_time() + 7000000;
    while (!(key ? activated : bool(response))) {
        check(g_get_monotonic_time() < deadline, "Timed out waiting for response");
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(5000);
    }
}
int main(int argc, char **argv)
try {
    check(argc == 2, "Expected work directory");
    fs::path work = argv[1];
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing bus");
    auto id = identity(bus.get(), work / "identities", g_dbus_connection_get_unique_name(bus.get()));
    save(id, "org.example.Tools");
    g_dbus_connection_signal_subscribe(
        bus.get(), portal, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *sig, GVariant *args,
           gpointer) {
            if (!strcmp(sig, "Response"))
                response.reset(g_variant_ref(args));
            if (!strcmp(sig, "Activated")) {
                const char *id;
                g_variant_get_child(args, 1, "&s", &id);
                activated = !strcmp(id, "show");
            }
        },
        nullptr, nullptr);
    auto call = [&](string iface, const char *method, GVariant *args) {
        GError *e = nullptr;
        Var r(g_dbus_connection_call_sync(bus.get(), portal, path, ("org.freedesktop.portal." + iface).c_str(),
                                          method, args, nullptr, G_DBUS_CALL_FLAGS_NONE, 6000, nullptr, &e),
              g_variant_unref);
        success(e);
        return r;
    };
    auto ask = [&](const char *iface, const char *method, GVariant *args, guint expected = 0) {
        response.reset();
        call(iface, method, args);
        wait_for();
        guint code;
        g_variant_get_child(response.get(), 0, "u", &code);
        check(code == expected, string("Unexpected response to ") + method + " " + std::to_string(code));
        return Var(g_variant_get_child_value(response.get(), 1), g_variant_unref);
    };
    auto opts = []() {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "handle_token", g_variant_new_string("tool"));
        g_variant_builder_add(&b, "{sv}", "session_handle_token", g_variant_new_string("session"));
        return g_variant_builder_end(&b);
    };
    auto shot = ask("Screenshot", "Screenshot", g_variant_new("(s@a{sv})", "", opts()));
    const char *uri;
    check(g_variant_lookup(shot.get(), "uri", "&s", &uri), "No screenshot");
    auto file = take(g_filename_from_uri(uri, nullptr, nullptr));
    int w, h;
    check(gdk_pixbuf_get_file_info(file.c_str(), &w, &h) && w == 960 && h == 720, "Bad screenshot");
    auto color = ask("Screenshot", "PickColor", g_variant_new("(s@a{sv})", "", opts()));
    double x, y, z;
    check(g_variant_lookup(color.get(), "color", "(ddd)", &x, &y, &z), "No color");
    g_print("screenshot_and_color=pass\n");
    gchar *bytes;
    gsize n;
    check(g_file_get_contents(file.c_str(), &bytes, &n, nullptr), "Missing icon data");
    std::unique_ptr<GBytes, decltype(&g_bytes_unref)> png(g_bytes_new_take(bytes, n), g_bytes_unref);
    Obj<GIcon> icon(g_bytes_icon_new(png.get()), g_object_unref);
    auto approved = ask("DynamicLauncher", "PrepareInstall",
                        g_variant_new("(ssv@a{sv})", "", "Tools", g_icon_serialize(icon.get()), opts()));
    const char *token;
    check(g_variant_lookup(approved.get(), "token", "&s", &token), "No install token");
    constexpr auto entry = "org.example.Tools.demo.desktop";
    call("DynamicLauncher", "Install",
         g_variant_new("(sssa{sv})", token, entry, "[Desktop Entry]\nType=Application\nExec=fake --arg %U\n",
                       nullptr));
    auto result = call("DynamicLauncher", "GetDesktopEntry", g_variant_new("(s)", entry));
    const char *data;
    g_variant_get(result.get(), "(&s)", &data);
    check(strstr(data, "flatpak-compat-desktop") && !strstr(data, "Exec=fake"), "Untrusted Exec");
    call("DynamicLauncher", "GetIcon", g_variant_new("(s)", entry));
    call("DynamicLauncher", "Uninstall", g_variant_new("(sa{sv})", entry, nullptr));
    check(!fs::exists(work / "permission-data/dynamic/applications" / entry), "Launcher still installed");
    g_print("dynamic_launcher=pass\n");
    auto session = ask("GlobalShortcuts", "CreateSession", g_variant_new("(@a{sv})", opts()));
    const char *handle;
    check(g_variant_lookup(session.get(), "session_handle", "&s", &handle), "No shortcut session");
    GVariantBuilder keys, spec;
    g_variant_builder_init(&keys, G_VARIANT_TYPE("a(sa{sv})"));
    g_variant_builder_init(&spec, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&spec, "{sv}", "preferred_trigger", g_variant_new_string("CTRL+F8"));
    g_variant_builder_add(&keys, "(sa{sv})", "show", &spec);
    auto bound =
        ask("GlobalShortcuts", "BindShortcuts", g_variant_new("(oa(sa{sv})s@a{sv})", handle, &keys, "", opts()));
    Var list(g_variant_lookup_value(bound.get(), "shortcuts", nullptr), g_variant_unref);
    check(list && g_variant_n_children(list.get()) == 1, "Shortcut not bound");
    wait_for(true);
    g_print("global_shortcuts=pass\n");
    ask("Print", "PreparePrint",
        g_variant_new("(ssa{sv}a{sv}@a{sv})", "", "Native Print", nullptr, nullptr, opts()), 1);
    g_print("gtk_print_cancel=pass\n");
    return 0;
} catch (const std::exception &e) {
    g_printerr("Tools test: %s\n", e.what());
    return 1;
}
