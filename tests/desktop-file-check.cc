#include "../src/native-documents.hh"
#include <iostream>

using namespace desk;
constexpr auto service = "org.freedesktop.portal.Desktop";
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto open_uri = "org.freedesktop.portal.OpenURI";
constexpr auto exchange = "org.freedesktop.portal.FileTransfer";
using Reply = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
static guint response = 99;
static bool closed = false;
static bool wait_for(bool (*done)(), int ms = 2500)
{
    auto end = g_get_monotonic_time() + 1000 * ms;
    do {
        while (g_main_context_iteration(nullptr, false)) {
        }
        if (done())
            return true;
        g_usleep(10000);
    } while (g_get_monotonic_time() < end);
    return false;
}
int main(int argc, char **argv)
try {
    check(argc == 3, "Expected WORK FILE");
    fs::path work = argv[1], test = argv[2];
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing bus");
    g_dbus_connection_signal_subscribe(
        bus.get(), service, "org.freedesktop.portal.Request", "Response", nullptr, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *v, gpointer) {
            g_variant_get_child(v, 0, "u", &response);
        },
        nullptr, nullptr);
    g_dbus_connection_signal_subscribe(
        bus.get(), service, exchange, "TransferClosed", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, gpointer) {
            closed = true;
        },
        nullptr, nullptr);
    auto call = [&](const char *iface, const char *method, GVariant *args, int fd = -1, string expected = "",
                    const char *obj = path) {
        GError *e = nullptr;
        Obj<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        if (fd >= 0)
            check(g_unix_fd_list_append(fds.get(), fd, nullptr) == 0, "Invalid fd");
        Reply r(g_dbus_connection_call_with_unix_fd_list_sync(
                    bus.get(), service, iface == exchange ? "/org/freedesktop/portal/documents" : obj, iface,
                    method, args, nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, fd < 0 ? nullptr : fds.get(), nullptr,
                    nullptr, &e),
                g_variant_unref);
        if (expected.empty())
            success(e);
        else {
            check(e && take(g_dbus_error_get_remote_error(e)) == "org.freedesktop.portal.Error." + expected,
                  "Wrong rejection: " + expected);
            g_error_free(e);
        }
        return r;
    };
    auto options = [](const char *token, bool ask) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "handle_token", g_variant_new_string(token));
        g_variant_builder_add(&b, "{sv}", "ask", g_variant_new_boolean(ask));
        return g_variant_new("(sh@a{sv})", "", 0, g_variant_builder_end(&b));
    };
    Fd in(open(test.c_str(), O_RDONLY)), outside(open((work / "outside.txt").c_str(), O_RDONLY)),
        bad(open("/dev/null", O_RDONLY));
    call(open_uri, "OpenFile", options("outside", false), outside.n, "NotAllowed");
    call(open_uri, "OpenFile", options("device", false), bad.n, "InvalidArgument");
    call(open_uri, "OpenFile", options("normal", false), in.n);
    check(wait_for([] { return response == 0; }), "OpenFile failed");
    response = 99;
    auto req = call(open_uri, "OpenFile", options("cancel", true), in.n);
    const char *object;
    g_variant_get(req.get(), "(&o)", &object);
    call("org.freedesktop.portal.Request", "Close", nullptr, -1, "", object);
    check(!wait_for([] { return response != 99; }, 150), "Cancelled request dispatched");
    std::cout << "portal_default_cancel_fd_validation=pass\n";
    auto start = call(exchange, "StartTransfer", g_variant_new("(a{sv})", nullptr));
    const char *token;
    g_variant_get(start.get(), "(&s)", &token);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("ah"));
    g_variant_builder_add(&b, "h", 0);
    call(exchange, "AddFiles", g_variant_new("(saha{sv})", token, &b, nullptr), in.n);
    auto r = call(exchange, "RetrieveFiles", g_variant_new("(sa{sv})", token, nullptr));
    char **files = nullptr;
    g_variant_get(r.get(), "(^as)", &files);
    check(files[0] && test == files[0] && !files[1], "File transfer mismatch");
    g_strfreev(files);
    check(wait_for([] { return closed; }), "Transfer not closed");
    std::cout << "portal_transfer=pass\n";
    Documents docs;
    docs.work = work;
    docs.root = work / "desktop-files";
    auto original = docs.root / "draft.txt";
    save(original, "initial");
    auto copy = docs.export_file("org.example.NativeEditor", original, true, false);
    save(copy, "edited");
    auto wait_edit = [&](const string &expected) {
        for (int n = 0; n < 100; ++n) {
            while (g_main_context_iteration(nullptr, false)) {
            }
            string text;
            std::ifstream(original) >> text;
            if (text == expected)
                return true;
            g_usleep(15000);
        }
        return false;
    };
    check(wait_edit("edited"), "No writeback");
    save(original, "independent");
    save(copy, "conflict");
    wait_for([] { return false; }, 550);
    check(wait_edit("independent"), "Original lost");
    bool found = false;
    for (auto &p : fs::recursive_directory_iterator(docs.root / "Recovered Flatpak files")) {
        string value;
        if (p.is_regular_file() && (std::ifstream(p.path()) >> value) && value == "conflict")
            found = true;
    }
    check(found, "Missing conflict recovery");
    std::cout << "document_writeback_conflict=pass\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
