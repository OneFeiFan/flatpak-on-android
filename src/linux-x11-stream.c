/* Publish X11 frames through a private PipeWire server. */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xfixes.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#define FRAME_RATE 12
#define MAX_SIZE 8192

struct capture {
    Display *display;
    const char *frame_file;
    Window root, window;
    Pixmap pixmap;
    int width, height;
    int source_width, source_height, border;
    bool show_cursor, failed;
    struct pw_main_loop *loop;
    struct pw_stream *stream;
    struct spa_source *timer;
};

static int x11_error;

static int remember_x11_error(Display *display, XErrorEvent *event) {
    (void)display;
    x11_error = event->error_code;
    return 0;
}

static bool supports_windows(Display *display) {
    int event_base, error_base, major, minor;
    return XCompositeQueryExtension(display, &event_base, &error_base)
        && XCompositeQueryVersion(display, &major, &minor) && (major > 0 || minor >= 2);
}

static bool supported_window(const XWindowAttributes *attr) {
    return attr->class == InputOutput && attr->map_state == IsViewable
        && attr->width > 0 && attr->height > 0 && attr->width <= MAX_SIZE && attr->height <= MAX_SIZE
        && attr->visual->red_mask == 0xff0000 && attr->visual->green_mask == 0xff00
        && attr->visual->blue_mask == 0xff;
}

static unsigned char *property(Display *display, Window window, Atom name, Atom type,
                               int wanted_format, unsigned long limit, unsigned long *count) {
    Atom actual_type;
    int format;
    unsigned long remaining;
    unsigned char *data = NULL;
    if (XGetWindowProperty(display, window, name, 0, limit, False, type,
            &actual_type, &format, count, &remaining, &data) != Success
        || actual_type != type || format != wanted_format) {
        if (data)
            XFree(data);
        return NULL;
    }
    return data;
}

static int list_windows(Display *display, Window root) {
    if (!supports_windows(display))
        return EXIT_FAILURE;
    const Atom stack = XInternAtom(display, "_NET_CLIENT_LIST_STACKING", False);
    const Atom name = XInternAtom(display, "_NET_WM_NAME", False);
    const Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
    const Atom type = XInternAtom(display, "_NET_WM_WINDOW_TYPE", False);
    const Atom dock = XInternAtom(display, "_NET_WM_WINDOW_TYPE_DOCK", False);
    const Atom desktop = XInternAtom(display, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    unsigned long count;
    Window *windows = (Window *)property(display, root, stack, XA_WINDOW, 32, 512, &count);
    /* A newly mapped window can precede the first stacking change. */
    if (!windows || !count) {
        if (windows)
            XFree(windows);
        const Atom clients = XInternAtom(display, "_NET_CLIENT_LIST", False);
        windows = (Window *)property(display, root, clients, XA_WINDOW, 32, 512, &count);
    }
    if (!windows)
        return EXIT_SUCCESS;
    for (unsigned long i = count; i > 0; --i) {
        Window window = windows[i - 1];
        XWindowAttributes attr;
        if (!XGetWindowAttributes(display, window, &attr) || !supported_window(&attr))
            continue;
        unsigned long types_count;
        Atom *types = (Atom *)property(display, window, type, XA_ATOM, 32, 16, &types_count);
        bool ignored = false;
        if (types) {
            for (unsigned long j = 0; j < types_count; ++j)
                ignored |= types[j] == dock || types[j] == desktop;
            XFree(types);
        }
        if (ignored)
            continue;
        unsigned long title_length = 0;
        char *title = (char *)property(display, window, name, utf8, 8, 64, &title_length);
        if (!title && XFetchName(display, window, &title))
            title_length = strnlen(title, 256);
        for (unsigned long j = 0; title && j < title_length; ++j)
            if ((unsigned char)title[j] < ' ' || title[j] == 127)
                title[j] = ' ';
        printf("%lu\t%d\t%d\t%.*s\n", window, attr.width, attr.height,
               (int)title_length, title ? title : "");
        if (title)
            XFree(title);
    }
    XFree(windows);
    return EXIT_SUCCESS;
}

static void release_pixmap(struct capture *capture) {
    if (capture->pixmap)
        XFreePixmap(capture->display, capture->pixmap);
    capture->pixmap = None;
}

static bool update_pixmap(struct capture *capture) {
    Display *display = capture->display;
    XWindowAttributes attr;
    release_pixmap(capture);
    if (!XGetWindowAttributes(display, capture->window, &attr) || !supported_window(&attr))
        return false;
    XSync(display, False);
    x11_error = 0;
    Pixmap pixmap = XCompositeNameWindowPixmap(display, capture->window);
    Window root;
    int x, y;
    unsigned int width, height, border, depth;
    if (!XGetGeometry(display, pixmap, &root, &x, &y, &width, &height, &border, &depth))
        return false;
    if (x11_error || width < (unsigned)attr.width || height < (unsigned)attr.height) {
        XFreePixmap(display, pixmap);
        return false;
    }
    capture->pixmap = pixmap;
    capture->source_width = attr.width;
    capture->source_height = attr.height;
    capture->border = width == (unsigned)(attr.width + 2 * attr.border_width)
        && height == (unsigned)(attr.height + 2 * attr.border_width) ? attr.border_width : 0;
    return true;
}

static void read_window_events(struct capture *capture) {
    Display *display = capture->display;
    while (XPending(display)) {
        XEvent event;
        XNextEvent(display, &event);
        if (event.type == DestroyNotify && event.xdestroywindow.window == capture->window) {
            release_pixmap(capture);
            pw_main_loop_quit(capture->loop);
            return;
        }
        if (event.type == UnmapNotify) {
            release_pixmap(capture);
        } else if (event.type == MapNotify
            || (event.type == ConfigureNotify
                && (!capture->pixmap || event.xconfigure.width != capture->source_width
                    || event.xconfigure.height != capture->source_height
                    || event.xconfigure.border_width != capture->border))) {
            update_pixmap(capture);
        }
    }
}

static void window_events(void *user, int fd, uint32_t mask) {
    struct capture *capture = user;
    (void)fd;
    if (mask & SPA_IO_IN)
        read_window_events(capture);
    if (mask & (SPA_IO_ERR | SPA_IO_HUP))
        pw_main_loop_quit(capture->loop);
}

static bool pointer_over_window(struct capture *capture, int *x, int *y) {
    Display *display = capture->display;
    Window root, top, child;
    int root_x, root_y, window_x, window_y;
    unsigned int mask;
    if (!XQueryPointer(display, capture->window, &root, &child, &root_x, &root_y, &window_x, &window_y, &mask)
        || window_x < 0 || window_y < 0
        || window_x >= capture->source_width || window_y >= capture->source_height
        || !XTranslateCoordinates(display, capture->window, capture->root, window_x, window_y,
                                  &root_x, &root_y, &top))
        return false;
    // The WM can reparent a client window inside a frame. Only draw the
    // pointer if that frame, or the client itself, is above the pointer.
    for (Window window = capture->window; window != None && window != capture->root;) {
        if (window == top) {
            *x = window_x;
            *y = window_y;
            return true;
        }
        Window parent, *children;
        unsigned int count;
        if (!XQueryTree(display, window, &root, &parent, &children, &count))
            return false;
        if (children)
            XFree(children);
        window = parent;
    }
    return false;
}

static void composite_cursor(struct capture *capture, uint8_t *pixels, int stride) {
    int pointer_x = 0, pointer_y = 0;
    if (capture->window != capture->root && !pointer_over_window(capture, &pointer_x, &pointer_y))
        return;
    XFixesCursorImage *cursor = XFixesGetCursorImage(capture->display);
    if (!cursor)
        return;
    if (capture->window == capture->root) {
        pointer_x = cursor->x;
        pointer_y = cursor->y;
    } else {
        pointer_x = pointer_x * capture->width / capture->source_width;
        pointer_y = pointer_y * capture->height / capture->source_height;
    }
    for (int row = 0; row < cursor->height; row++) {
        int y = pointer_y - cursor->yhot + row;
        if (y < 0 || y >= capture->height)
            continue;
        for (int col = 0; col < cursor->width; col++) {
            int x = pointer_x - cursor->xhot + col;
            if (x < 0 || x >= capture->width)
                continue;
            uint32_t rgba = cursor->pixels[row * cursor->width + col];
            uint8_t *pixel = pixels + y * stride + x * 4;
            unsigned transparency = 255 - (rgba >> 24);
            for (int channel = 0; channel < 3; channel++) {
                unsigned color = (rgba >> (8 * channel)) & 255;
                pixel[channel] = SPA_MIN(255, color + pixel[channel] * transparency / 255);
            }
        }
    }
    XFree(cursor);
}

static void copy_frame(struct capture *capture, const XImage *frame, uint8_t *pixels, uint32_t stride) {
    if (frame->width == capture->width && frame->height == capture->height) {
        for (int row = 0; row < capture->height; ++row)
            memcpy(pixels + row * stride, frame->data + row * frame->bytes_per_line, stride);
        return;
    }
    for (int y = 0; y < capture->height; ++y) {
        const uint32_t *source = (const uint32_t *)(frame->data
            + (y * frame->height / capture->height) * frame->bytes_per_line);
        uint32_t *dest = (uint32_t *)(pixels + y * stride);
        for (int x = 0; x < capture->width; ++x)
            dest[x] = source[x * frame->width / capture->width];
    }
}

static void process_frame(void *user) {
    struct capture *capture = user;
    bool window_only = capture->window != capture->root;
    if (window_only)
        read_window_events(capture);
    struct pw_buffer *buffer = pw_stream_dequeue_buffer(capture->stream);
    if (!buffer)
        return;
    struct spa_data *plane = &buffer->buffer->datas[0];
    const uint32_t stride = capture->width * 4;
    const uint32_t size = stride * capture->height;
    plane->chunk->offset = 0;
    plane->chunk->stride = stride;
    plane->chunk->size = 0;
    Drawable source = window_only ? capture->pixmap : capture->root;
    if (capture->frame_file && plane->data && plane->maxsize >= size) {
        FILE *frame = fopen(capture->frame_file, "rb");
        if (frame) {
            if (fread(plane->data, 1, size, frame) == size)
                plane->chunk->size = size;
            fclose(frame);
        }
    } else if (source && plane->data && plane->maxsize >= size) {
        XImage *frame = XGetImage(capture->display, source, capture->border, capture->border,
                                 capture->source_width, capture->source_height, AllPlanes, ZPixmap);
        if (frame && frame->bits_per_pixel == 32 && frame->byte_order == LSBFirst
            && (window_only || (frame->red_mask == 0xff0000 && frame->green_mask == 0xff00 && frame->blue_mask == 0xff))) {
            copy_frame(capture, frame, plane->data, stride);
            if (capture->show_cursor)
                composite_cursor(capture, plane->data, stride);
            plane->chunk->size = size;
        }
        if (frame)
            XDestroyImage(frame);
    }
    pw_stream_queue_buffer(capture->stream, buffer);
}

static void timer(void *user, uint64_t expirations) {
    struct capture *capture = user;
    (void)expirations;
    pw_stream_trigger_process(capture->stream);
}

static void stop(void *user, int signal_number) {
    struct capture *capture = user;
    (void)signal_number;
    pw_main_loop_quit(capture->loop);
}

static void state_changed(void *user, enum pw_stream_state previous, enum pw_stream_state state, const char *error) {
    struct capture *capture = user;
    struct pw_loop *loop = pw_main_loop_get_loop(capture->loop);
    (void)previous;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "PipeWire stream: %s\n", error);
        capture->failed = true;
        pw_main_loop_quit(capture->loop);
    } else if (state == PW_STREAM_STATE_PAUSED) {
        pw_loop_update_timer(loop, capture->timer, NULL, NULL, false);
    } else if (state == PW_STREAM_STATE_STREAMING) {
        struct timespec first = { .tv_nsec = 1 };
        struct timespec interval = { .tv_nsec = SPA_NSEC_PER_SEC / FRAME_RATE };
        pw_loop_update_timer(loop, capture->timer, &first, &interval, false);
    }
}

static void format_changed(void *user, uint32_t id, const struct spa_pod *format) {
    if (id != SPA_PARAM_Format || !format)
        return;
    struct capture *capture = user;
    uint8_t buffer[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    int stride = capture->width * 4;
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * capture->height),
            SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd)),
    };
    pw_stream_update_params(capture->stream, params, SPA_N_ELEMENTS(params));
}

static const struct pw_stream_events EVENTS = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = state_changed,
    .param_changed = format_changed,
    .process = process_frame,
};

static bool select_window(struct capture *capture, const char *id, const char *size) {
    char *end;
    errno = 0;
    unsigned long window = strtoul(id, &end, 10);
    char extra;
    if (errno || !window || window == capture->root || *end
        || sscanf(size, "%dx%d%c", &capture->width, &capture->height, &extra) != 2
        || capture->width < 1 || capture->height < 1 || capture->width > MAX_SIZE || capture->height > MAX_SIZE
        || !supports_windows(capture->display))
        return false;
    capture->window = window;
    XSelectInput(capture->display, window, StructureNotifyMask);
    XCompositeRedirectWindow(capture->display, window, CompositeRedirectAutomatic);
    XSync(capture->display, False);
    return !x11_error && update_pixmap(capture);
}

int main(int argc, char **argv) {
    struct capture capture = { 0 };
    if (argc == 4 && !strcmp(argv[1], "--frame-file")) {
        char extra;
        if (sscanf(argv[3], "%dx%d%c", &capture.width, &capture.height, &extra) != 2
            || capture.width < 1 || capture.width > 640 || capture.height < 1 || capture.height > 480)
            return EXIT_FAILURE;
        capture.frame_file = argv[2];
    } else {
        capture.display = XOpenDisplay(NULL);
        if (!capture.display)
            return EXIT_FAILURE;
        XSetErrorHandler(remember_x11_error);
        capture.root = capture.window = DefaultRootWindow(capture.display);
        if (argc == 2 && !strcmp(argv[1], "--list-windows")) {
            int result = list_windows(capture.display, capture.root);
            XCloseDisplay(capture.display);
            return result;
        }
        capture.width = DisplayWidth(capture.display, DefaultScreen(capture.display));
        capture.height = DisplayHeight(capture.display, DefaultScreen(capture.display));
        capture.source_width = capture.width;
        capture.source_height = capture.height;
        int event_base, error_base;
        int arg = 1;
        if (arg < argc && !strcmp(argv[arg], "--cursor")) {
            capture.show_cursor = XFixesQueryExtension(capture.display, &event_base, &error_base);
            ++arg;
        }
        if (arg < argc && (argc - arg != 3 || strcmp(argv[arg], "--window")
                           || !select_window(&capture, argv[arg + 1], argv[arg + 2]))) {
            fprintf(stderr, "The selected X11 window is unavailable\n");
            XCloseDisplay(capture.display);
            return EXIT_FAILURE;
        }
    }

    pw_init(NULL, NULL);
    capture.loop = pw_main_loop_new(NULL);
    struct pw_loop *loop = pw_main_loop_get_loop(capture.loop);
    if (capture.window != capture.root)
        pw_loop_add_io(loop, ConnectionNumber(capture.display), SPA_IO_IN | SPA_IO_ERR | SPA_IO_HUP,
                       false, window_events, &capture);
    capture.timer = pw_loop_add_timer(loop, timer, &capture);
    pw_loop_add_signal(loop, SIGTERM, stop, &capture);
    pw_loop_add_signal(loop, SIGINT, stop, &capture);
    capture.stream = pw_stream_new_simple(loop, "fpc-x11-cast",
        pw_properties_new(PW_KEY_NODE_NAME, "fpc-x11-cast", PW_KEY_MEDIA_CLASS, "Video/Source", NULL),
        &EVENTS, &capture);
    uint8_t buffer[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    struct spa_video_info_raw info = {
        .format = SPA_VIDEO_FORMAT_BGRx,
        .size = SPA_RECTANGLE(capture.width, capture.height),
        .framerate = SPA_FRACTION(FRAME_RATE, 1),
    };
    const struct spa_pod *params[] = { spa_format_video_raw_build(&builder, SPA_PARAM_EnumFormat, &info) };
    int connected = pw_stream_connect(capture.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                      PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS,
                                      params, SPA_N_ELEMENTS(params));
    if (connected >= 0)
        pw_main_loop_run(capture.loop);
    pw_stream_destroy(capture.stream);
    pw_main_loop_destroy(capture.loop);
    pw_deinit();
    if (capture.display) {
        release_pixmap(&capture);
        XCloseDisplay(capture.display);
    }
    return (connected < 0 || capture.failed) ? EXIT_FAILURE : EXIT_SUCCESS;
}
