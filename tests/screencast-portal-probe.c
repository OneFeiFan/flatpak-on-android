#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <string.h>
#include <unistd.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define CAST "org.freedesktop.portal.ScreenCast"
#define CAMERA "org.freedesktop.portal.Camera"
#define REQUEST "org.freedesktop.portal.Request"
#define SESSION "org.freedesktop.portal.Session"
#define TEST_OFFSET 32
#define PATTERN_WIDTH 128
#define PATTERN_HEIGHT 64
#define LEFT_COLOR 0xe04020
#define RIGHT_COLOR 0x2080e0
#define COVER_COLOR 0xb020b0

struct response {
    GMainLoop *loop;
    GVariant *values;
    guint code;
};

static gboolean request_timeout(gpointer user_data)
{
    (void)user_data;
    g_error("Timed out waiting for the ScreenCast portal response");
    return G_SOURCE_REMOVE;
}

static void receive_response(GDBusConnection *bus, const char *sender, const char *path,
                             const char *interface, const char *signal, GVariant *parameters,
                             gpointer user_data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
    struct response *result = user_data;
    g_variant_get(parameters, "(u@a{sv})", &result->code, &result->values);
    g_main_loop_quit(result->loop);
}

static GVariant *request(GDBusConnection *bus, const char *interface,
                         const char *method, const char *token, GVariant *parameters)
{
    g_autofree char *sender = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
    g_strdelimit(sender, ".", '_');
    g_autofree char *path = g_strdup_printf(DESKTOP "/request/%s/%s", sender, token);
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    struct response result = { .loop = loop };
    guint filter = g_dbus_connection_signal_subscribe(bus, PORTAL, REQUEST, "Response", path, NULL,
                                                      G_DBUS_SIGNAL_FLAGS_NONE, receive_response, &result, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, PORTAL, DESKTOP, interface, method, parameters,
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &error);
    if (!reply)
        g_error("%s: %s", method, error->message);
    const char *returned;
    g_variant_get(reply, "(&o)", &returned);
    g_assert_cmpstr(returned, ==, path);
    guint timer = g_timeout_add_seconds(60, request_timeout, NULL);
    g_main_loop_run(loop);
    g_source_remove(timer);
    g_dbus_connection_signal_unsubscribe(bus, filter);
    g_assert_cmpuint(result.code, ==, 0);
    return result.values;
}

struct frame_check {
    struct pw_main_loop *loop;
    struct pw_stream *stream;
    int width, height;
    unsigned offset;
    unsigned frames;
    uint64_t bytes;
    bool camera;
};

static bool test_pixels(const struct spa_data *plane, size_t stride, unsigned offset)
{
    const struct spa_chunk *chunk = plane->chunk;
    const size_t y = offset + 32, left = offset + 32, right = offset + 96;
    if (!plane->data || !chunk || chunk->stride < 0 ||
        (chunk->stride && (size_t)chunk->stride != stride) ||
        chunk->offset > plane->maxsize || chunk->size > plane->maxsize - chunk->offset ||
        chunk->size < y * stride + (right + 1) * sizeof(uint32_t))
        return false;
    const uint8_t *row = SPA_PTROFF(plane->data, chunk->offset + y * stride, const uint8_t);
    uint32_t l, r;
    memcpy(&l, row + left * sizeof(l), sizeof(l));
    memcpy(&r, row + right * sizeof(r), sizeof(r));
    return (l & 0xffffff) == LEFT_COLOR && (r & 0xffffff) == RIGHT_COLOR;
}

static void sample_frame(void *user_data)
{
    struct frame_check *test = user_data;
    struct pw_buffer *buffer = pw_stream_dequeue_buffer(test->stream);
    if (!buffer)
        return;
    struct spa_data *plane = buffer->buffer->datas;
    bool valid_camera_frame = test->camera && buffer->buffer->n_datas &&
        test->width && test->height && plane->data && plane->chunk &&
        plane->chunk->size >= (size_t)test->width * test->height * 4 &&
        plane->chunk->offset <= plane->maxsize && plane->chunk->size <= plane->maxsize - plane->chunk->offset;
    if (valid_camera_frame ||
        (!test->camera && buffer->buffer->n_datas && test_pixels(plane, test->width * 4U, test->offset))) {
        test->frames++;
        test->bytes += buffer->buffer->datas[0].chunk->size;
    }
    pw_stream_queue_buffer(test->stream, buffer);
    if (test->frames == 3)
        pw_main_loop_quit(test->loop);
}

static void consumer_format(void *user_data, uint32_t id, const struct spa_pod *format)
{
    if (!format || id != SPA_PARAM_Format)
        return;
    struct frame_check *test = user_data;
    if (test->camera) {
        struct spa_video_info_raw negotiated;
        if (spa_format_video_raw_parse(format, &negotiated) < 0)
            g_error("Could not parse Android camera format");
        test->width = negotiated.size.width;
        test->height = negotiated.size.height;
    }
    uint8_t raw[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(raw, sizeof(raw));
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_size, SPA_POD_Int(test->width * test->height * 4),
            SPA_PARAM_BUFFERS_stride, SPA_POD_Int(test->width * 4),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd)),
    };
    pw_stream_update_params(test->stream, params, SPA_N_ELEMENTS(params));
}

static void deadline(void *user_data, uint64_t expirations)
{
    (void)expirations;
    pw_main_loop_quit(user_data);
}

static void verify_frames(int fd, guint node, int width, int height, unsigned offset, bool camera)
{
    pw_init(NULL, NULL);
    struct frame_check test = { .loop = pw_main_loop_new(NULL), .width = width, .height = height,
                                .offset = offset, .camera = camera };
    g_assert_nonnull(test.loop);
    struct pw_loop *loop = pw_main_loop_get_loop(test.loop);
    struct pw_context *context = pw_context_new(loop, NULL, 0);
    g_assert_nonnull(context);
    struct pw_core *core = pw_context_connect_fd(context, fd, NULL, 0);
    g_assert_nonnull(core);
    static const struct pw_stream_events events = {
        PW_VERSION_STREAM_EVENTS,
        .process = sample_frame,
        .param_changed = consumer_format,
    };
    test.stream = pw_stream_new(core, "Flatpak ScreenCast probe",
        pw_properties_new(PW_KEY_MEDIA_CLASS, "Stream/Input/Video", PW_KEY_MEDIA_TYPE, "Video", NULL));
    g_assert_nonnull(test.stream);
    struct spa_hook listener;
    pw_stream_add_listener(test.stream, &listener, &events, &test);
    uint8_t backing[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(backing, sizeof(backing));
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&SPA_RECTANGLE(width, height)),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
                &SPA_FRACTION(30, 1), &SPA_FRACTION(1, 1), &SPA_FRACTION(120, 1))),
    };
    if (camera) {
        spa_pod_builder_init(&builder, backing, sizeof(backing));
        params[0] = spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(
                &SPA_RECTANGLE(640, 480), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(640, 480)),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
                &SPA_FRACTION(12, 1), &SPA_FRACTION(1, 1), &SPA_FRACTION(120, 1)));
    }
    g_assert_cmpint(pw_stream_connect(test.stream, PW_DIRECTION_INPUT, node,
                    PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                    params, SPA_N_ELEMENTS(params)), >=, 0);
    struct spa_source *timer = pw_loop_add_timer(loop, deadline, test.loop);
    struct timespec timeout = { .tv_sec = 15 };
    pw_loop_update_timer(loop, timer, &timeout, NULL, false);
    pw_main_loop_run(test.loop);
    g_assert_cmpuint(test.frames, ==, 3);
    g_print("%s_flatpak_frames=%u bytes=%" G_GUINT64_FORMAT " size=%dx%d client=%s uid=%u\n",
            camera ? "camera" : "screencast", test.frames, test.bytes,
            test.width, test.height, pw_get_library_version(), (unsigned)getuid());
    pw_stream_destroy(test.stream);
    pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(test.loop);
    pw_deinit();
}

static void wait_for_window(Display *display, Window window, int width, int height)
{
    XWindowAttributes attributes;
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (XGetWindowAttributes(display, window, &attributes) && attributes.map_state == IsViewable
            && attributes.width == width && attributes.height == height)
            return;
        g_usleep(20 * G_TIME_SPAN_MILLISECOND);
    }
    g_error("X11 window failed to reach %dx%d", width, height);
}

static void draw_pattern(Display *display, Window pattern, int width, int height)
{
    GC paint = XCreateGC(display, pattern, 0, NULL);
    XSetForeground(display, paint, LEFT_COLOR);
    XFillRectangle(display, pattern, paint, 0, 0, width / 2, height);
    XSetForeground(display, paint, RIGHT_COLOR);
    XFillRectangle(display, pattern, paint, width / 2, 0, width / 2, height);
    XFreeGC(display, paint);
    XSync(display, False);
}

static Window cover_and_resize_window(Display *display, Window root, Window pattern)
{
    const int width = PATTERN_WIDTH * 2, height = PATTERN_HEIGHT * 2;
    XResizeWindow(display, pattern, width, height);
    wait_for_window(display, pattern, width, height);
    int x, y;
    Window child;
    g_assert_true(XTranslateCoordinates(display, pattern, root, 0, 0, &x, &y, &child));
    XSetWindowAttributes attr = { .override_redirect = True, .background_pixel = COVER_COLOR };
    Window cover = XCreateWindow(display, root, x, y, width, height, 0,
        CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &attr);
    XMapRaised(display, cover);
    draw_pattern(display, pattern, width, height);
    XImage *root_pixel = XGetImage(display, root, x + 5, y + 5, 1, 1, AllPlanes, ZPixmap);
    g_assert_nonnull(root_pixel);
    g_assert_cmphex(XGetPixel(root_pixel, 0, 0) & 0xffffff, ==, COVER_COLOR);
    XDestroyImage(root_pixel);
    return cover;
}

static void session_closed(GDBusConnection *bus, const char *sender, const char *path,
                           const char *interface, const char *signal, GVariant *parameters,
                           gpointer user_data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)signal; (void)parameters;
    g_main_loop_quit(user_data);
}

static void verify_window_close(GDBusConnection *bus, const char *session, Display *display, Window window)
{
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    guint filter = g_dbus_connection_signal_subscribe(bus, PORTAL, SESSION, "Closed", session, NULL,
                                                      G_DBUS_SIGNAL_FLAGS_NONE, session_closed, loop, NULL);
    guint timer = g_timeout_add_seconds(10, request_timeout, NULL);
    XDestroyWindow(display, window);
    XSync(display, False);
    g_main_loop_run(loop);
    g_source_remove(timer);
    g_dbus_connection_signal_unsubscribe(bus, filter);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reopened = g_dbus_connection_call_sync(bus, PORTAL, DESKTOP, CAST,
        "OpenPipeWireRemote", g_variant_new("(oa{sv})", session, NULL), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    g_assert_null(reopened);
    g_assert_nonnull(error);
    g_autofree char *name = g_dbus_error_get_remote_error(error);
    g_assert_cmpstr(name, ==, "org.freedesktop.portal.Error.NotAllowed");
    g_print("screencast_window_session_closed=pass\n");
}

static void verify_camera(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus)
        g_error("Session bus: %s", error->message);
    g_print("camera_waiting_for_consent=1\n");
    g_variant_unref(request(bus, CAMERA, "AccessCamera", "camera_access",
                             g_variant_new_parsed("({'handle_token': <'camera_access'>},)")));
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) remote = g_dbus_connection_call_with_unix_fd_list_sync(bus, PORTAL, DESKTOP, CAMERA,
        "OpenPipeWireRemote", g_variant_new("(a{sv})", NULL), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &fds, NULL, &error);
    if (!remote)
        g_error("Camera OpenPipeWireRemote: %s", error->message);
    int index;
    g_variant_get(remote, "(h)", &index);
    int fd = g_unix_fd_list_get(fds, index, &error);
    g_assert_cmpint(fd, >=, 0);
    verify_frames(fd, PW_ID_ANY, 640, 480, 0, true);
}

int main(int argc, char **argv)
{
    bool window_only = argc == 2 && !strcmp(argv[1], "--window");
#ifndef FPC_TEST_LINUX
    g_assert_true(g_file_test("/.flatpak-info", G_FILE_TEST_IS_REGULAR));
    g_assert_cmpuint(getuid(), >=, 10000);
#endif
    if (argc == 2 && !strcmp(argv[1], "--camera")) {
        verify_camera();
        return 0;
    }
    Display *display = XOpenDisplay(NULL);
    g_assert_nonnull(display);
    Window root = DefaultRootWindow(display);
    XSetWindowAttributes attrs = { .override_redirect = !window_only, .background_pixel = 0x404040 };
    Window pattern = XCreateWindow(display, root, TEST_OFFSET, TEST_OFFSET, PATTERN_WIDTH, PATTERN_HEIGHT, 0,
        CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &attrs);
    if (window_only)
        XStoreName(display, pattern, "ScreenCast test window");
    XMapRaised(display, pattern);
    wait_for_window(display, pattern, PATTERN_WIDTH, PATTERN_HEIGHT);
    if (!window_only) {
        draw_pattern(display, pattern, PATTERN_WIDTH, PATTERN_HEIGHT);
    } else {
        /* A mapped window is not necessarily in the WM's list yet. */
        const Atom clients = XInternAtom(display, "_NET_CLIENT_LIST", False);
        bool listed = false;
        for (int i = 0; i < 100 && !listed; ++i) {
            Atom type;
            int format;
            unsigned long count, after;
            unsigned char *list = NULL;
            if (XGetWindowProperty(display, root, clients, 0, 512, False, XA_WINDOW,
                                   &type, &format, &count, &after, &list) == Success &&
                type == XA_WINDOW && format == 32)
                for (unsigned long k = 0; k < count; k++)
                    listed |= ((Window *)list)[k] == pattern;
            if (list)
                XFree(list);
            if (!listed)
                g_usleep(20000);
        }
        g_assert_true(listed);
    }

    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus)
        g_error("Session bus: %s", error->message);
    g_autoptr(GVariant) created = request(bus, CAST, "CreateSession", "cast_create",
        g_variant_new_parsed("({'handle_token': <'cast_create'>, 'session_handle_token': <'cast_probe'>},)"));
    const char *session;
    g_assert_true(g_variant_lookup(created, "session_handle", "&s", &session));
    const guint kind = window_only ? 2u : 1u;
    g_variant_unref(request(bus, CAST, "SelectSources", "cast_select", g_variant_new_parsed(
        "(%o, {'handle_token': <'cast_select'>, 'types': <%u>})", session, kind)));
    g_print("screencast_waiting_for_consent=1\n");
    g_autoptr(GVariant) started = request(bus, CAST, "Start", "cast_start",
        g_variant_new_parsed("(%o, '', {'handle_token': <'cast_start'>})", session));
    g_autoptr(GVariant) streams = g_variant_lookup_value(started, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    g_assert_nonnull(streams);
    g_assert_cmpuint(g_variant_n_children(streams), ==, 1);
    g_autoptr(GVariant) properties = NULL;
    guint node;
    g_variant_get_child(streams, 0, "(u@a{sv})", &node, &properties);
    int width, height;
    g_assert_true(g_variant_lookup(properties, "size", "(ii)", &width, &height));
    guint actual_kind;
    g_assert_true(g_variant_lookup(properties, "source_type", "u", &actual_kind));
    g_assert_cmpuint(actual_kind, ==, kind);
    Window cover = None;
    if (window_only) {
        g_assert_cmpint(width, ==, PATTERN_WIDTH);
        g_assert_cmpint(height, ==, PATTERN_HEIGHT);
        cover = cover_and_resize_window(display, root, pattern);
    } else {
        /* The consent dialog may have exposed part of the test window. Like
         * an X11 client handling Expose, repaint before validating pixels. */
        draw_pattern(display, pattern, PATTERN_WIDTH, PATTERN_HEIGHT);
    }

    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) remote = g_dbus_connection_call_with_unix_fd_list_sync(bus, PORTAL, DESKTOP, CAST,
        "OpenPipeWireRemote", g_variant_new("(oa{sv})", session, NULL), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &fds, NULL, &error);
    if (!remote)
        g_error("OpenPipeWireRemote: %s", error->message);
    int index;
    g_variant_get(remote, "(h)", &index);
    int fd = g_unix_fd_list_get(fds, index, &error);
    g_assert_cmpint(fd, >=, 0);
    verify_frames(fd, node, width, height, window_only ? 0 : TEST_OFFSET, false);
    if (window_only) {
        g_print("screencast_window_covered_and_resized=pass\n");
        verify_window_close(bus, session, display, pattern);
        XDestroyWindow(display, cover);
    } else {
        g_autoptr(GVariant) closed = g_dbus_connection_call_sync(bus, PORTAL, session, SESSION, "Close",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 8000, NULL, &error);
        if (!closed)
            g_error("Close: %s", error->message);
        XDestroyWindow(display, pattern);
    }
    XCloseDisplay(display);
    return 0;
}
