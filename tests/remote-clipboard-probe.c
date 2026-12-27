#include <errno.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <string.h>
#include <unistd.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define REMOTE "org.freedesktop.portal.RemoteDesktop"
#define CLIPBOARD "org.freedesktop.portal.Clipboard"
#define REQUEST "org.freedesktop.portal.Request"
#define SESSION "org.freedesktop.portal.Session"
#ifndef STATE
#define STATE "/work/remote-clipboard-check/"
#endif
#define TEXT "text/plain;charset=utf-8"
#define PNG "image/png"

struct response {
    GMainLoop *loop;
    GVariant *values;
};

struct offers {
    const char *session;
    const char *mime;
    gboolean local, remote;
};

static GVariant *call(GDBusConnection *bus, const char *path, const char *interface,
                      const char *method, GVariant *parameters)
{
    g_autoptr(GError) error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, PORTAL, path, interface, method,
        parameters, NULL, G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &error);
    if (!reply)
        g_error("%s: %s", method, error->message);
    return reply;
}

static gboolean timeout(gpointer data)
{
    g_error("Timed out waiting for %s", (const char *)data);
    return G_SOURCE_REMOVE;
}

static void receive(GDBusConnection *bus, const char *sender, const char *path,
                    const char *interface, const char *signal, GVariant *parameters, gpointer user_data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
    struct response *state = user_data;
    state->values = g_variant_ref(parameters);
    g_main_loop_quit(state->loop);
}

static void track_offer(GDBusConnection *bus, const char *sender, const char *path,
                        const char *interface, const char *signal, GVariant *parameters, gpointer user_data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
    struct offers *offer = user_data;
    const char *session;
    g_autoptr(GVariant) options = NULL;
    g_variant_get(parameters, "(&o@a{sv})", &session, &options);
    if (strcmp(session, offer->session))
        return;
    gboolean owns;
    g_auto(GStrv) types = NULL;
    if (g_variant_lookup(options, "session_is_owner", "b", &owns) &&
        g_variant_lookup(options, "mime_types", "^as", &types) &&
        g_strv_contains((const char * const *)types, offer->mime)) {
        if (owns)
            offer->remote = TRUE;
        else
            offer->local = TRUE;
    }
}

static void await_offer(const gboolean *offered)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        if (*offered)
            return;
        g_usleep(20 * G_TIME_SPAN_MILLISECOND);
    }
    g_error("Expected a clipboard ownership and MIME type notification");
}

static GVariant *request(GDBusConnection *bus, const char *interface, const char *method,
                         const char *token, GVariant *parameters, guint expected)
{
    g_autofree char *sender = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
    g_strdelimit(sender, ".", '_');
    g_autofree char *path = g_strdup_printf(DESKTOP "/request/%s/%s", sender, token);
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    struct response state = { .loop = loop };
    guint filter = g_dbus_connection_signal_subscribe(bus, PORTAL, REQUEST, "Response", path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, receive, &state, NULL);
    g_autoptr(GVariant) reply = call(bus, DESKTOP, interface, method, parameters);
    const char *returned;
    g_variant_get(reply, "(&o)", &returned);
    g_assert_cmpstr(returned, ==, path);
    guint deadline = g_timeout_add_seconds(60, timeout, (gpointer)method);
    g_main_loop_run(loop);
    g_source_remove(deadline);
    g_dbus_connection_signal_unsubscribe(bus, filter);
    guint code;
    GVariant *results;
    g_variant_get(state.values, "(u@a{sv})", &code, &results);
    g_variant_unref(state.values);
    g_assert_cmpuint(code, ==, expected);
    return results;
}

static int clipboard_fd(GDBusConnection *bus, const char *method, GVariant *parameters, gboolean allowed)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync(bus, PORTAL, DESKTOP, CLIPBOARD,
        method, parameters, G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &fds, NULL, &error);
    if (!allowed) {
        g_assert_null(reply);
        g_assert_nonnull(error);
        g_autofree char *name = g_dbus_error_get_remote_error(error);
        g_assert_cmpstr(name, ==, "org.freedesktop.portal.Error.NotAllowed");
        return -1;
    }
    if (!reply)
        g_error("%s: %s", method, error->message);
    int index;
    g_variant_get(reply, "(h)", &index);
    int fd = g_unix_fd_list_get(fds, index, &error);
    g_assert_cmpint(fd, >=, 0);
    return fd;
}

static void marker(const char *file)
{
    g_assert_true(g_file_set_contents(file, "", 0, NULL));
}

static void await_file(const char *file)
{
    gint64 deadline = g_get_monotonic_time() + 8 * G_TIME_SPAN_SECOND;
    while (g_get_monotonic_time() < deadline) {
        if (g_file_test(file, G_FILE_TEST_EXISTS))
            return;
        g_autofree char *failure = NULL;
        if (g_file_get_contents(STATE "peer-error", &failure, NULL, NULL))
            g_error("X11 peer: %s", failure);
        g_usleep(25 * G_TIME_SPAN_MILLISECOND);
    }
    g_error("The X11 peer did not create %s", file);
}

int main(int argc, char **argv)
{
    gboolean screen = argc == 2 && !strcmp(argv[1], "--screen");
    gboolean deny = argc == 2 && !strcmp(argv[1], "--deny");
    gboolean png = argc == 2 && !strcmp(argv[1], "--png");
    const char *format = png ? PNG : TEXT;
#ifndef FPC_TEST_LINUX
    g_assert_true(g_file_test("/.flatpak-info", G_FILE_TEST_IS_REGULAR));
    g_assert_cmpuint(getuid(), >=, 10000);
#endif
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_assert_nonnull(bus);
    g_autoptr(GVariant) created = request(bus, REMOTE, "CreateSession", "cb_create",
        g_variant_new_parsed("({'handle_token': <'cb_create'>, 'session_handle_token': <'remote_clipboard'>},)"), 0);
    const char *session;
    g_assert_true(g_variant_lookup(created, "session_handle", "&s", &session));
    g_variant_unref(request(bus, REMOTE, "SelectDevices", "cb_devices",
        g_variant_new_parsed("(%o, {'handle_token': <'cb_devices'>, 'types': <uint32 0>})", session), 0));
    clipboard_fd(bus, "SelectionRead", g_variant_new("(os)", session, format), FALSE);
    g_variant_unref(call(bus, DESKTOP, CLIPBOARD, "RequestClipboard", g_variant_new("(oa{sv})", session, NULL)));
    if (screen)
        g_variant_unref(request(bus, "org.freedesktop.portal.ScreenCast", "SelectSources", "cb_screen",
            g_variant_new_parsed("(%o, {'handle_token': <'cb_screen'>, 'types': <uint32 1>})", session), 0));
    await_file(STATE "local-ready");
    struct offers offers = { .session = session, .mime = format };
    guint offer_subscription = g_dbus_connection_signal_subscribe(bus, PORTAL, CLIPBOARD, "SelectionOwnerChanged",
        DESKTOP, NULL, G_DBUS_SIGNAL_FLAGS_NONE, track_offer, &offers, NULL);
    g_print("remote_clipboard_waiting_for_consent=1\n");
    g_autoptr(GVariant) started = request(bus, REMOTE, "Start", "cb_start",
        g_variant_new_parsed("(%o, '', {'handle_token': <'cb_start'>})", session), deny ? 1 : 0);
    if (deny) {
        g_dbus_connection_signal_unsubscribe(bus, offer_subscription);
        clipboard_fd(bus, "SelectionRead", g_variant_new("(os)", session, format), FALSE);
        g_variant_unref(call(bus, session, SESSION, "Close", NULL));
        marker(STATE "denied");
        await_file(STATE "local-intact");
        g_print("remote_clipboard_cancel_kept_local_selection=pass uid=%u\n", (unsigned)getuid());
        return 0;
    }
    gboolean granted;
    g_assert_true(g_variant_lookup(started, "clipboard_enabled", "b", &granted) && granted);
    if (screen) {
        g_autoptr(GVariant) streams = g_variant_lookup_value(started, "streams", G_VARIANT_TYPE("a(ua{sv})"));
        g_assert_nonnull(streams);
        g_assert_cmpuint(g_variant_n_children(streams), ==, 1);
        g_print("remote_clipboard_with_screencast=pass\n");
    }
    await_offer(&offers.local);
    int fd = clipboard_fd(bus, "SelectionRead", g_variant_new("(os)", session, format), TRUE);
    char buffer[256] = {0};
    ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    g_assert_cmpint(length, >, 0);
    if (png) {
        g_assert_cmpint(length, >=, 24);
        g_assert_cmpint(memcmp(buffer, "\211PNG\r\n\032\n\0\0\0\rIHDR\0\0\0\2\0\0\0\2", 24), ==, 0);
    } else {
        g_assert_cmpstr(buffer, ==, "Linux → Flatpak 剪贴板 café\n");
    }
    g_print("remote_clipboard_linux_to_flatpak=pass mime=%s\n", format);

    g_autoptr(GDBusConnection) other = g_dbus_connection_new_for_address_sync(g_getenv("DBUS_SESSION_BUS_ADDRESS"),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, NULL);
    g_assert_nonnull(other);
    clipboard_fd(other, "SelectionRead", g_variant_new("(os)", session, format), FALSE);
    g_print("remote_clipboard_other_connection_denied=pass\n");

    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    struct response state = { .loop = loop };
    guint filter = g_dbus_connection_signal_subscribe(bus, PORTAL, CLIPBOARD, "SelectionTransfer", DESKTOP, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, receive, &state, NULL);
    g_variant_unref(call(bus, DESKTOP, CLIPBOARD, "SetSelection",
        g_variant_new_parsed("(%o, {'mime_types': <[%s]>})", session, format)));
    await_offer(&offers.remote);
    g_dbus_connection_signal_unsubscribe(bus, offer_subscription);
    g_print("remote_clipboard_ownership_signals=pass\n");
    marker(STATE "remote-ready");
    guint deadline = g_timeout_add_seconds(8, timeout, "Linux paste");
    g_main_loop_run(loop);
    g_source_remove(deadline);
    g_dbus_connection_signal_unsubscribe(bus, filter);
    const char *target_session, *mime;
    guint serial;
    g_variant_get(state.values, "(&o&su)", &target_session, &mime, &serial);
    g_assert_cmpstr(target_session, ==, session);
    g_assert_cmpstr(mime, ==, format);
    g_variant_unref(state.values);

    fd = clipboard_fd(bus, "SelectionWrite", g_variant_new("(ou)", session, serial), TRUE);
    GString *content = g_string_sized_new(150000);
    if (png) {
        gsize size;
        g_autofree guchar *data = g_base64_decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEklEQVR4nGNUTj3OwMDAxAAGAA86AVOfWY7hAAAAAElFTkSuQmCC", &size);
        g_string_append_len(content, (const char *)data, size);
    } else {
        for (int n = 0; n < 5000; ++n)
            g_string_append(content, "Flatpak → Linux 遠程 café\n");
    }
    for (size_t offset = 0; offset < content->len;) {
        ssize_t written = write(fd, content->str + offset, content->len - offset);
        if (written < 0 && errno == EINTR)
            continue;
        g_assert_cmpint(written, >, 0);
        offset += written;
    }
    size_t pasted_bytes = content->len;
    g_string_free(content, TRUE);
    close(fd);
    g_variant_unref(call(bus, DESKTOP, CLIPBOARD, "SelectionWriteDone", g_variant_new("(oub)", session, serial, TRUE)));
    await_file(STATE "pasted");
    g_print("remote_clipboard_flatpak_to_linux=pass mime=%s bytes=%zu\n", format, pasted_bytes);
    g_variant_unref(call(bus, session, SESSION, "Close", NULL));
    clipboard_fd(bus, "SelectionRead", g_variant_new("(os)", session, format), FALSE);
    marker(STATE "closed");
    await_file(STATE "local-restored");
    g_print("remote_clipboard_revoked_on_close=pass uid=%u\n", (unsigned)getuid());
    return 0;
}
