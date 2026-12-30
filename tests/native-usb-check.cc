// Test-only provider. No device paths are opened or enumerated.
#include "../src/native-usb-host.hh"
#include "../src/native-documents.hh"
#include <iostream>

namespace
{
using namespace desk;
constexpr auto usb = "org.freedesktop.portal.Usb";
constexpr auto dest = "org.freedesktop.portal.Desktop";
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto store = "org.freedesktop.impl.portal.PermissionStore";
constexpr auto app = "org.example.FpcUSB";
constexpr auto marker = "virtual-usb-device";
using Value = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
void provider(const fs::path &work)
{
    const auto address = work / "bridge";
    const auto fixture = work / "mock-device";
    save(fixture, marker);
    Fd readfd(open(fixture.c_str(), O_RDONLY | O_CLOEXEC));
    Fd writable(open(fixture.c_str(), O_RDWR | O_CLOEXEC));
    struct stat st {
    };
    check(!fstat(readfd.n, &st), "fstat");
    bool rejected = false;
    try {
        usbhost::describe(readfd.n, app);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected, "The real host must refuse a regular file");
    Fd listener(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    check(address.string().size() < sizeof addr.sun_path, "socket path");
    memcpy(addr.sun_path, address.c_str(), address.string().size() + 1);
    umask(0077);
    check(!bind(listener.n, reinterpret_cast<sockaddr *>(&addr), sizeof addr) && !listen(listener.n, 1), "listen");
    Fd peer(accept4(listener.n, nullptr, nullptr, SOCK_CLOEXEC));
    check(!usbhost::authorized(peer.n, getpid()), "Unrelated peer accepted");
    auto hello = string("FPC-USB-1 ") + app + " 1234 5678 06 01 R " + std::to_string(st.st_dev) + " " +
                 std::to_string(st.st_ino) + " " + std::to_string(st.st_rdev);
    check(send(peer.n, hello.data(), hello.size(), MSG_NOSIGNAL) == ssize_t(hello.size()), "send");
    char mode;
    check(recv(peer.n, &mode, 1, 0) == 1 && mode == 'R', "read-only request");
    rejected = false;
    try {
        usbhost::deliver(peer.n, writable.n, mode);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected, "Writable descriptor handed to read-only request");
    usbhost::deliver(peer.n, readfd.n, mode);
    check(recv(peer.n, &mode, 1, 0) == 1 && mode == 'R', "second read-only request");
    // A misbehaving provider sends an FD with stronger access than promised.
    usbhost::deliver(peer.n, writable.n, 'W');
    check(recv(peer.n, &mode, 1, 0) == 0, "Portal did not disconnect invalid provider");
}
struct Events {
    string path;
    unsigned code = 99, added = 0, removed = 0;
};
void wait_for(std::function<bool()> done)
{
    for (int i = 0; i < 250; i++) {
        while (g_main_context_iteration(nullptr, false)) {
        }
        if (done())
            return;
        g_usleep(10000);
    }
    throw std::runtime_error("Signal timeout");
}
void test(const fs::path &work)
{
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing private bus");
    Obj<GDBusConnection> other(g_dbus_connection_new_for_address_sync(
                                   g_getenv("DBUS_SESSION_BUS_ADDRESS"),
                                   GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                                   nullptr, nullptr, nullptr),
                               g_object_unref);
    check(bool(other), "Missing second connection");
    auto id = identity(bus.get(), work / "ids", g_dbus_connection_get_unique_name(bus.get()));
    auto set = [&](const char *key, const char *permission) {
        const char *values[] = {permission, nullptr};
        GError *error = nullptr;
        Value r(g_dbus_connection_call_sync(bus.get(), store, "/org/freedesktop/impl/portal/PermissionStore",
                                            store, "SetPermission",
                                            g_variant_new("(sbss^as)", "usb", true, key, app, values), nullptr,
                                            G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &error),
                g_variant_unref);
        success(error);
    };
    auto call = [&](const char *method, GVariant *params, bool reject = false, bool second = false,
                    GUnixFDList **fds = nullptr) {
        GError *error = nullptr;
        Value result(g_dbus_connection_call_with_unix_fd_list_sync(
                         second ? other.get() : bus.get(), dest, path, usb, method, params, nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 3500, nullptr, fds, nullptr, &error),
                     g_variant_unref);
        if (reject) {
            check(!result && error && g_dbus_error_is_remote_error(error),
                  string("Expected rejection for ") + method);
            g_error_free(error);
        } else
            success(error);
        return result;
    };
    auto deny = [&] { call("EnumerateDevices", g_variant_new("(a{sv})", nullptr), true); };
    auto meta = [&](const string &rules) {
        save(id.string() + ".flatpak-info", string("[Application]\nname=") + app + "\n[USB Devices]\n" + rules);
    };
    deny();
    save(id, app);
    string allow = "enumerable-devices=vnd:1234+dev:5678+cls:06:*;\n";
    meta(allow);
    deny(); // No blanket grant.
    set("usb", "yes");
    meta("");
    deny();
    meta("enumerable-devices=vnd:ffff;\n");
    deny();
    meta(allow + "hidden-devices=invalid;\n");
    deny();
    meta(allow + "hidden-devices=cls:06:01;\n");
    deny();
    meta(allow);
    set("usb:1234/5678/unavailable-serial", "no");
    deny();
    set("usb:1234/5678/unavailable-serial", "yes");
    save(id, "org.example.Other");
    deny();
    save(id, app);
    auto enumerate = [&](bool peer) {
        auto response = call("EnumerateDevices", g_variant_new("(a{sv})", nullptr), false, peer);
        Value list(g_variant_get_child_value(response.get(), 0), g_variant_unref);
        check(g_variant_n_children(list.get()) == 1, "Expected one device");
        const char *device;
        GVariant *fields = nullptr;
        g_variant_get_child(list.get(), 0, "(&s@a{sv})", &device, &fields);
        Value info(fields, g_variant_unref);
        gboolean writable = true;
        check(g_uuid_string_is_valid(device) && g_variant_lookup(fields, "writable", "b", &writable) && !writable,
              "Invalid USB metadata");
        return string(device);
    };
    auto device = enumerate(false);
    check(device != enumerate(true), "ID repeated across connections");
    std::cout << "usb_filters_permission_store_identity=pass\n";
    Events events;
    auto subscription = g_dbus_connection_signal_subscribe(
        bus.get(), dest, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *where, const char *, const char *signal, GVariant *params,
            gpointer data) {
            auto &events = *static_cast<Events *>(data);
            if (!strcmp(signal, "Response")) {
                events.path = where;
                g_variant_get_child(params, 0, "u", &events.code);
            } else if (!strcmp(signal, "DeviceEvents")) {
                Value list(g_variant_get_child_value(params, 1), g_variant_unref);
                const char *action, *id;
                GVariant *fields;
                g_variant_get_child(list.get(), 0, "(&s&s@a{sv})", &action, &id, &fields);
                g_variant_unref(fields);
                if (!strcmp(action, "add"))
                    events.added++;
                if (!strcmp(action, "remove"))
                    events.removed++;
            }
        },
        &events, nullptr);
    call("CreateSession", g_variant_new("(a{sv})", nullptr));
    wait_for([&] { return events.added == 1; });
    auto request = [&](bool writable, bool second, bool reject) {
        GVariantBuilder items, opts;
        g_variant_builder_init(&items, G_VARIANT_TYPE("a(sa{sv})"));
        g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&opts, "{sv}", "writable", g_variant_new_boolean(writable));
        g_variant_builder_add(&items, "(sa{sv})", device.c_str(), &opts);
        return call("AcquireDevices", g_variant_new("(sa(sa{sv})a{sv})", "", &items, nullptr), reject, second);
    };
    request(true, false, true);
    request(false, true, true);
    auto acquire = [&](bool accept) {
        auto req = request(false, false, false);
        const char *key;
        g_variant_get(req.get(), "(&o)", &key);
        int status = 0;
        // Use XTEST on the focused window. Passing the search stack to 'key'
        // sends KeyRelease to a dialog that GTK already closed on KeyPress.
        check(g_spawn_command_line_sync("timeout 6 xdotool search --onlyvisible --sync --name "
                                        "'^Allow USB device access$' windowfocus --sync",
                                        nullptr, nullptr, &status, nullptr) && status == 0,
              "Cannot focus isolated USB dialog");
        string action = "timeout 4 xdotool key ";
        action += accept ? "alt+a" : "Escape";
        check(g_spawn_command_line_sync(action.c_str(), nullptr, nullptr, &status, nullptr) && status == 0,
              "Cannot confirm isolated dialog");
        wait_for([&] { return events.path == key; });
        check(events.code == (accept ? 0u : 1u), "Wrong portal decision");
        return string(key);
    };
    auto finish = [&](const string &key, bool reject, bool second = false, GUnixFDList **fds = nullptr) {
        return call("FinishAcquireDevices", g_variant_new("(oa{sv})", key.c_str(), nullptr), reject, second, fds);
    };
    finish(acquire(false), true);
    string key = acquire(true);
    finish(key, true, true);
    GUnixFDList *received = nullptr;
    auto result = finish(key, false, false, &received);
    Obj<GUnixFDList> fds(received, g_object_unref);
    check(received && g_unix_fd_list_get_length(received) == 1, "Missing descriptor");
    gboolean finished = false, ok = false;
    g_variant_get_child(result.get(), 1, "b", &finished);
    Value devices(g_variant_get_child_value(result.get(), 0), g_variant_unref);
    const char *returned;
    GVariant *fields;
    int index = -1;
    g_variant_get_child(devices.get(), 0, "(&s@a{sv})", &returned, &fields);
    Value props(fields, g_variant_unref);
    check(device == returned && finished && g_variant_lookup(fields, "success", "b", &ok) && ok &&
              g_variant_lookup(fields, "fd", "h", &index),
          "Invalid finish result");
    Fd fd(g_unix_fd_list_get(received, index, nullptr));
    char data[32]{};
    check((fcntl(fd.n, F_GETFL) & O_ACCMODE) == O_RDONLY &&
              pread(fd.n, data, sizeof data, 0) == ssize_t(strlen(marker)) && !strcmp(data, marker),
          "Bad USB payload");
    finish(key, true);
    const char *ids[] = {device.c_str(), nullptr};
    call("ReleaseDevices", g_variant_new("(^asa{sv})", ids, nullptr), true, true);
    set("usb", "no");
    call("ReleaseDevices", g_variant_new("(^asa{sv})", ids, nullptr));
    deny();
    set("usb", "yes");
    std::cout << "usb_cancel_approve_finish_fd_release_no_replay=pass\n";
    received = nullptr;
    auto failure = finish(acquire(true), false, false, &received);
    if (received) {
        check(g_unix_fd_list_get_length(received) == 0, "Unexpected writable FD");
        g_object_unref(received);
    }
    wait_for([&] { return events.removed == 1; });
    deny();
    g_dbus_connection_signal_unsubscribe(bus.get(), subscription);
    std::cout << "usb_wrong_mode_disconnect_and_remove=pass\n";
}
} // namespace
int main(int argc, char **argv)
try {
    check(argc == 3 && g_getenv("USB_PRIVATE_TEST"), "Use tests/native-usb-check.sh");
    if (string(argv[1]) == "mock")
        provider(argv[2]);
    else
        test(argv[2]);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
