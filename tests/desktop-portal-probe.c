#include <gio/gio.h>
#include <X11/Xlib.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define SETTINGS "org.freedesktop.portal.Settings"
#define OPEN_URI "org.freedesktop.portal.OpenURI"
#define FILE_CHOOSER "org.freedesktop.portal.FileChooser"
#define REQUEST "org.freedesktop.portal.Request"
#define APPEARANCE "org.freedesktop.appearance"
#define URI "fpc-verify://desktop/a%20b?next=c%2Fd&count=1#section"

typedef struct {
    GMainLoop *loop;
    guint code;
    gboolean timed_out;
} Response;

static GVariant *call(GDBusConnection *bus, const char *path, const char *interface,
                      const char *method, GVariant *args)
{
    g_autoptr(GError) error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, PORTAL, path, interface, method, args,
                                                  NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    if (!reply)
        g_error("%s: %s", method, error->message);
    return reply;
}

static void expect_error(GDBusConnection *bus, const char *interface, const char *method,
                         GVariant *args, const char *name)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, PORTAL, DESKTOP, interface,
        method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    g_assert_null(reply);
    g_autofree char *remote_error = g_dbus_error_get_remote_error(error);
    g_assert_cmpstr(remote_error, ==, name);
}

static GVariant *request_options(const char *token, gboolean ask)
{
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "ask", g_variant_new_boolean(ask));
    return g_variant_builder_end(&options);
}

static GVariant *uri_arguments(const char *uri, const char *token, gboolean ask)
{
    return g_variant_new("(ss@a{sv})", "", uri, request_options(token, ask));
}

static void response_received(GDBusConnection *bus G_GNUC_UNUSED,
                              const char *sender G_GNUC_UNUSED, const char *path G_GNUC_UNUSED,
                              const char *interface G_GNUC_UNUSED, const char *signal G_GNUC_UNUSED,
                              GVariant *args, gpointer data)
{
    Response *response = data;
    g_autoptr(GVariant) results = NULL;
    g_variant_get(args, "(u@a{sv})", &response->code, &results);
    g_main_loop_quit(response->loop);
}

static gboolean finish_wait(gpointer data)
{
    Response *response = data;
    response->timed_out = TRUE;
    g_main_loop_quit(response->loop);
    return G_SOURCE_REMOVE;
}

static void wait_for(Response *response, guint milliseconds)
{
    response->timed_out = FALSE;
    guint timer = g_timeout_add(milliseconds, finish_wait, response);
    g_main_loop_run(response->loop);
    if (!response->timed_out)
        g_source_remove(timer);
}

static void setting_changed(GDBusConnection *bus G_GNUC_UNUSED,
                            const char *sender G_GNUC_UNUSED, const char *path G_GNUC_UNUSED,
                            const char *interface G_GNUC_UNUSED, const char *signal G_GNUC_UNUSED,
                            GVariant *args, gpointer data)
{
    Response *response = data;
    const char *namespace, *key;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(args, "(&s&sv)", &namespace, &key, &value);
    if (g_str_equal(namespace, APPEARANCE) && g_str_equal(key, "reduced-motion")) {
        response->code = g_variant_get_uint32(value);
        g_main_loop_quit(response->loop);
    }
}

static void verify_settings_change(GDBusConnection *bus)
{
    Display *display = XOpenDisplay(NULL);
    g_assert_nonnull(display);
    Window root = DefaultRootWindow(display);
    g_autofree char *selection_name = g_strdup_printf("_XSETTINGS_S%d", DefaultScreen(display));
    Atom selection = XInternAtom(display, selection_name, False);
    Atom property = XInternAtom(display, "_XSETTINGS_SETTINGS", False);
    g_assert_cmpuint(XGetSelectionOwner(display, selection), ==, None);
    Window manager = XCreateSimpleWindow(display, root, 0, 0, 1, 1, 0, 0, 0);

    /* Publish an integer XSETTINGS value on the private test display. */
    const char name[] = "Gtk/EnableAnimations";
    struct {
        guint8 byte_order, padding[3];
        guint32 serial, count;
        guint8 type, reserved;
        guint16 name_length;
        char name[sizeof(name) - 1];
        guint32 changed_at, value;
    } settings = {
        .byte_order = LSBFirst, .serial = GUINT32_TO_LE(1), .count = GUINT32_TO_LE(1),
        .name_length = GUINT16_TO_LE(sizeof(name) - 1),
        .changed_at = GUINT32_TO_LE(1), .value = GUINT32_TO_LE(1)
    };
    G_STATIC_ASSERT(sizeof(settings) == 44);
    memcpy(settings.name, name, sizeof(settings.name));
    XChangeProperty(display, manager, property, property, 8, PropModeReplace,
                    (const unsigned char *)&settings, sizeof(settings));

    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    Response response = {loop, G_MAXUINT, FALSE};
    guint subscription = g_dbus_connection_signal_subscribe(bus, PORTAL, SETTINGS, "SettingChanged",
        DESKTOP, APPEARANCE, G_DBUS_SIGNAL_FLAGS_NONE, setting_changed, &response, NULL);
    g_autoptr(GVariant) previous = call(bus, DESKTOP, SETTINGS, "ReadOne",
                                       g_variant_new("(ss)", APPEARANCE, "reduced-motion"));
    XSetSelectionOwner(display, selection, manager, CurrentTime);
    XEvent announced = {.xclient = { .type = ClientMessage, .display = display, .window = root,
        .message_type = XInternAtom(display, "MANAGER", False), .format = 32,
        .data.l = {CurrentTime, selection, manager, 0, 0} }};
    XSendEvent(display, root, False, StructureNotifyMask, &announced);
    XFlush(display);
    wait_for(&response, 5000);
    g_assert_false(response.timed_out);
    g_assert_cmpuint(response.code, ==, 0);
    g_dbus_connection_signal_unsubscribe(bus, subscription);
    XCloseDisplay(display);
}

static char *request_path(GDBusConnection *bus, const char *token)
{
    g_autofree char *sender = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
    g_strdelimit(sender, ".", '_');
    return g_strdup_printf(DESKTOP "/request/%s/%s", sender, token);
}

static guint open_uri(GDBusConnection *bus, const char *uri, const char *token, gboolean ask)
{
    g_autofree char *path = request_path(bus, token);
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    Response response = {loop, G_MAXUINT, FALSE};
    guint subscription = g_dbus_connection_signal_subscribe(bus, PORTAL, REQUEST, "Response", path,
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, response_received, &response, NULL);
    g_autoptr(GVariant) handle = call(bus, DESKTOP, OPEN_URI, "OpenURI", uri_arguments(uri, token, ask));
    const char *returned;
    g_variant_get(handle, "(&o)", &returned);
    g_assert_cmpstr(returned, ==, path);
    if (ask) {
        wait_for(&response, 500);
        g_assert_true(response.timed_out);
        expect_error(bus, FILE_CHOOSER, "OpenFile", uri_arguments("Duplicate request", token, FALSE),
                     "org.freedesktop.portal.Error.Exists");
        g_autoptr(GVariant) closed = call(bus, path, REQUEST, "Close", NULL);
        wait_for(&response, 250);
        g_assert_true(response.timed_out);
    } else {
        wait_for(&response, 5000);
        g_assert_false(response.timed_out);
    }
    g_dbus_connection_signal_unsubscribe(bus, subscription);
    return response.code;
}

static GVariant *call_open_file(GDBusConnection *bus, int fd, const char *token,
                                gboolean ask, GError **error)
{
    g_autoptr(GUnixFDList) descriptors = g_unix_fd_list_new();
    int index = g_unix_fd_list_append(descriptors, fd, NULL);
    g_assert_cmpint(index, >=, 0);
    return g_dbus_connection_call_with_unix_fd_list_sync(
        bus, PORTAL, DESKTOP, OPEN_URI, "OpenFile",
        g_variant_new("(sh@a{sv})", "", index, request_options(token, ask)),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 5000, descriptors, NULL, NULL, error);
}

static void expect_file_error(GDBusConnection *bus, int fd, const char *name)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = call_open_file(bus, fd, "rejected_file", FALSE, &error);
    g_assert_null(reply);
    g_autofree char *remote = g_dbus_error_get_remote_error(error);
    g_assert_cmpstr(remote, ==, name);
}

static void verify_file_handoff(GDBusConnection *bus, const char *filename, const char *mode)
{
    gboolean ask = !g_str_equal(mode, "default");
    gboolean cancel = g_str_equal(mode, "cancel");
    if (!ask) {
        g_autoptr(GVariant) reply = call(bus, DESKTOP, "org.freedesktop.DBus.Properties", "Get",
                                        g_variant_new("(ss)", OPEN_URI, "version"));
        g_autoptr(GVariant) version = NULL;
        g_variant_get(reply, "(v)", &version);
        g_assert_cmpuint(g_variant_get_uint32(version), >=, 2);

        int outside = open("/work/portal-open-file/outside.txt", O_RDONLY | O_CLOEXEC);
        g_assert_cmpint(outside, >=, 0);
        expect_file_error(bus, outside, "org.freedesktop.portal.Error.NotAllowed");
        close(outside);
        int pipe_fds[2];
        g_assert_cmpint(pipe(pipe_fds), ==, 0);
        expect_file_error(bus, pipe_fds[0], "org.freedesktop.portal.Error.InvalidArgument");
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        puts("portal_open_file_descriptor_validation=pass");
    }

    g_autofree char *path = request_path(bus, mode);
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    Response response = {loop, G_MAXUINT, FALSE};
    guint subscription = g_dbus_connection_signal_subscribe(bus, PORTAL, REQUEST, "Response", path,
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, response_received, &response, NULL);
    int fd = open(filename, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) handle = call_open_file(bus, fd, mode, ask, &error);
    close(fd);
    if (!handle)
        g_error("OpenFile: %s", error->message);
    const char *returned;
    g_variant_get(handle, "(&o)", &returned);
    g_assert_cmpstr(returned, ==, path);
    if (cancel) {
        wait_for(&response, 300);
        g_assert_true(response.timed_out);
        g_autoptr(GVariant) closed = call(bus, path, REQUEST, "Close", NULL);
        wait_for(&response, 200);
        g_assert_true(response.timed_out);
    } else {
        wait_for(&response, ask ? 30000 : 5000);
        g_assert_false(response.timed_out);
        g_assert_cmpuint(response.code, ==, 0);
    }
    g_dbus_connection_signal_unsubscribe(bus, subscription);
    printf("portal_open_file_%s=pass uid=%u\n", mode, (unsigned)getuid());
}

int main(int argc, char **argv)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus)
        g_error("Session bus: %s", error->message);
    g_assert_true(g_file_test("/.flatpak-info", G_FILE_TEST_IS_REGULAR));
    g_assert_cmpuint(getuid(), >=, 10000);
    if (argc == 4 && g_str_equal(argv[1], "--open-file")) {
        verify_file_handoff(bus, argv[2], argv[3]);
        return 0;
    }

    g_autoptr(GVariant) read_one = call(bus, DESKTOP, SETTINGS, "ReadOne",
                                      g_variant_new("(ss)", APPEARANCE, "color-scheme"));
    g_autoptr(GVariant) legacy = call(bus, DESKTOP, SETTINGS, "Read",
                                    g_variant_new("(ss)", APPEARANCE, "color-scheme"));
    g_autoptr(GVariant) value = NULL;
    g_autoptr(GVariant) wrapped = NULL;
    g_variant_get(read_one, "(v)", &value);
    g_variant_get(legacy, "(v)", &wrapped);
    g_autoptr(GVariant) legacy_value = g_variant_get_variant(wrapped);
    g_assert_cmpuint(g_variant_get_uint32(value), ==, 1);
    g_assert_true(g_variant_equal(value, legacy_value));
    const char *patterns[] = {"org.freedesktop.appear*", NULL};
    g_autoptr(GVariant) all = call(bus, DESKTOP, SETTINGS, "ReadAll", g_variant_new("(^as)", patterns));
    g_autoptr(GVariant) namespaces = g_variant_get_child_value(all, 0);
    g_autoptr(GVariant) appearance = g_variant_lookup_value(namespaces, APPEARANCE, G_VARIANT_TYPE_VARDICT);
    guint reduced_motion = 0;
    g_assert_nonnull(appearance);
    g_assert_true(g_variant_lookup(appearance, "reduced-motion", "u", &reduced_motion));
    g_assert_cmpuint(reduced_motion, ==, 1);
    expect_error(bus, SETTINGS, "ReadOne", g_variant_new("(ss)", APPEARANCE, "unknown"),
                 "org.freedesktop.portal.Error.NotFound");
    verify_settings_change(bus);
    printf("settings_uid=%u dark=1 reduced_motion=1 legacy_read=pass setting_changed=pass\n", (unsigned)getuid());

    expect_error(bus, OPEN_URI, "OpenURI", uri_arguments("file:///tmp/not-shared", "file_uri", FALSE),
                 "org.freedesktop.portal.Error.InvalidArgument");
    g_assert_cmpuint(open_uri(bus, URI, "ok", FALSE), ==, 0);
    g_assert_cmpuint(open_uri(bus, "fpc-unregistered://desktop/", "no_handler", FALSE), ==, 2);
    g_assert_cmpuint(open_uri(bus, URI, "cancelled", TRUE), ==, G_MAXUINT);
    g_autoptr(GVariant) file = call(bus, DESKTOP, FILE_CHOOSER, "OpenFile",
                                   uri_arguments("File chooser probe", "regression", FALSE));
    const char *file_request;
    g_variant_get(file, "(&o)", &file_request);
    g_autoptr(GVariant) closed = call(bus, file_request, REQUEST, "Close", NULL);
    puts("open_uri_default=pass no_handler=pass file_uri_rejected=pass request_close=pass duplicate_token=pass file_chooser=pass");
    return 0;
}
