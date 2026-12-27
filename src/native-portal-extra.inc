// Linux desktop services. Only the private session bus and display are used.
Object<GMemoryMonitor> memory_{nullptr, g_object_unref};
guint memory_timer_ = 0;
guint8 last_warning_ = 0;
gint64 next_warning_ = 0;

void warn_memory(guint8 level)
{
    if (!level) {
        last_warning_ = 0;
        return;
    }
    const auto now = g_get_monotonic_time();
    if (level > last_warning_ || now >= next_warning_) {
        emit(nullptr, desktop, memory_monitor, "LowMemoryWarning", g_variant_new("(y)", level));
        next_warning_ = now + 30000000;
    }
    last_warning_ = level;
}

// The private Linux session often has no system bus or low-memory-monitor daemon.
// Use the kernel's estimate of available memory, not MemFree (which omits caches).
static guint8 memory_level(std::istream &input)
{
    guint64 total = 0, available = 0;
    bool found = false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream row(line);
        std::string key, unit;
        guint64 n;
        if (!(row >> key >> n >> unit) || unit != "kB")
            continue;
        if (key == "MemTotal:")
            total = n;
        if (key == "MemAvailable:") {
            available = n;
            found = true;
        }
        if (found && total) {
            double percent = 100. * available / total;
            return percent < 3    ? G_MEMORY_MONITOR_WARNING_LEVEL_CRITICAL
                   : percent < 6  ? G_MEMORY_MONITOR_WARNING_LEVEL_MEDIUM
                   : percent < 10 ? G_MEMORY_MONITOR_WARNING_LEVEL_LOW
                                  : 0;
        }
    }
    return 0;
}

void setup_extra(const Config &config)
{
    registrations_.push_back(register_interface(desktop, memory_monitor));
    memory_.reset(g_memory_monitor_dup_default());
    if (memory_ && !strstr(G_OBJECT_TYPE_NAME(memory_.get()), "Portal"))
        g_signal_connect(memory_.get(), "low-memory-warning",
                         G_CALLBACK(+[](GMemoryMonitor *, GMemoryMonitorWarningLevel level, gpointer data) {
                             static_cast<Portal *>(data)->warn_memory(std::clamp(int(level), 0, 255));
                         }),
                         this);
    if (access("/proc/meminfo", R_OK) == 0)
        memory_timer_ = g_timeout_add_seconds(
            5,
            +[](gpointer data) -> gboolean {
                std::ifstream input("/proc/meminfo");
                static_cast<Portal *>(data)->warn_memory(memory_level(input));
                return G_SOURCE_CONTINUE;
            },
            this);
    if (identities_.empty())
        return;
    registrations_.push_back(register_interface(desktop, account));
    registrations_.push_back(register_interface(desktop, email));
    if (GDK_IS_X11_DISPLAY(gdk_display_get_default())) {
        registrations_.push_back(register_interface(desktop, wallpaper));
        restore_wallpaper();
    }
    if (!config.capture_backend.empty())
        setup_capture(config.capture_backend);
}
void stop_extra()
{
    if (memory_)
        g_signal_handlers_disconnect_by_data(memory_.get(), this);
    if (memory_timer_)
        g_source_remove(memory_timer_);
    for (auto id : capture_signals_)
        g_dbus_connection_signal_unsubscribe(bus_, id);
    if (capture_registration_)
        g_dbus_connection_unregister_object(bus_, capture_registration_);
    capture_alive_.reset();
}

static void extra_dialog(Request &r, const char *title, const std::string &text, const char *button)
{
    r.dialog = gtk_dialog_new_with_buttons(title, nullptr, GTK_DIALOG_MODAL, "_Cancel", GTK_RESPONSE_CANCEL,
                                           button, GTK_RESPONSE_ACCEPT, nullptr);
    gtk_dialog_set_default_response(GTK_DIALOG(r.dialog), GTK_RESPONSE_CANCEL);
    auto *label = gtk_label_new(text.c_str());
    gtk_label_set_line_wrap(GTK_LABEL(label), true);
    gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 55);
    auto *area = gtk_dialog_get_content_area(GTK_DIALOG(r.dialog));
    gtk_container_set_border_width(GTK_CONTAINER(area), 14);
    gtk_container_add(GTK_CONTAINER(area), label);
}
static void validate_extra(bool valid, const char *reason)
{
    if (!valid)
        throw std::invalid_argument(reason);
}
static std::string string_option(GVariant *options, const char *key, size_t limit = 4096)
{
    Variant value(g_variant_lookup_value(options, key, nullptr), g_variant_unref);
    if (!value)
        return {};
    validate_extra(g_variant_is_of_type(value.get(), G_VARIANT_TYPE_STRING) &&
                       g_variant_get_size(value.get()) <= limit + 1,
                   "Invalid string option");
    return g_variant_get_string(value.get(), nullptr);
}
void share_account(Request &r, const std::string &app, GVariant *options)
{
    std::string reason = string_option(options, "reason", 512);
    std::string id = g_get_user_name(), name = g_get_real_name();
    if (name.empty() || name == "Unknown")
        name = id;
    desk::check(!id.empty() && g_utf8_validate(id.c_str(), -1, nullptr) &&
                    g_utf8_validate(name.c_str(), -1, nullptr),
                "No Linux account");
    extra_dialog(r, "Share Linux account",
                 app + " requests your Linux account.\n\nID: " + id + "\nName: " + name +
                     (reason.empty() ? "" : "\n\nReason supplied by the app:\n" + reason),
                 "_Share");
    r.action = [this, id, name](std::string key, int code) {
        if (code != GTK_RESPONSE_ACCEPT)
            return finish(key, 1);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "id", g_variant_new_string(id.c_str()));
        g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(name.c_str()));
        // This session has no exported avatar. Never publish a host path.
        g_variant_builder_add(&b, "{sv}", "image", g_variant_new_string(""));
        finish(key, 0, g_variant_builder_end(&b));
    };
}

// Only read regular descriptors explicitly passed by the application. Never
// reopen their names or accept a file:// URI pointing into the host.
static std::string read_extra_fd(int fd, size_t maximum)
{
    struct stat st {
    };
    validate_extra(!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 && uint64_t(st.st_size) <= maximum,
                   "Expected a bounded regular file");
    int flags = fcntl(fd, F_GETFL);
    validate_extra(flags >= 0 && !(flags & O_PATH) && (flags & O_ACCMODE) != O_WRONLY, "Readable FD required");
    std::string data(st.st_size, '\0');
    for (size_t done = 0; done < data.size();) {
        auto n = pread(fd, data.data() + done, data.size() - done, done);
        if (n < 0 && errno == EINTR)
            continue;
        desk::check(n > 0, "Unable to read attachment");
        done += n;
    }
    return data;
}
static std::string escape_mail(const std::string &text)
{
    return desk::take(g_uri_escape_string(text.c_str(), "@", false));
}
static std::string recipients(GVariant *opts, const char *key)
{
    std::string list;
    auto append = [&](const std::string &address) {
        validate_extra(
            address.size() <= 320 &&
                g_regex_match_simple(
                    R"re(\A[a-zA-Z0-9.!#$%&'*+/=?^_`{|}~-]+@[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?(?:\.[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?)*\z)re",
                    address.c_str(), GRegexCompileFlags(0), GRegexMatchFlags(0)),
            "Invalid email address");
        list += (list.empty() ? "" : ",") + escape_mail(address);
    };
    if (!strcmp(key, "addresses")) {
        auto single = string_option(opts, "address");
        if (!single.empty())
            append(single);
    }
    Variant values(g_variant_lookup_value(opts, key, nullptr), g_variant_unref);
    if (values) {
        validate_extra(g_variant_is_of_type(values.get(), G_VARIANT_TYPE_STRING_ARRAY) &&
                           g_variant_n_children(values.get()) <= 64,
                       "Invalid address list");
        GVariantIter iter;
        const char *item;
        g_variant_iter_init(&iter, values.get());
        while (g_variant_iter_next(&iter, "&s", &item))
            append(item);
    }
    return list;
}
struct Attachment {
    desk::Fd fd;
    std::string name;
};
void compose_email(Request &r, const std::string &app, GVariant *options, GDBusMethodInvocation *call)
{
    auto subject = string_option(options, "subject");
    auto body = string_option(options, "body", 65536);
    auto activation = string_option(options, "activation_token", 1024);
    validate_extra(subject.find_first_of("\r\n") == std::string::npos, "Email subject contains a newline");
    auto to = recipients(options, "addresses"), cc = recipients(options, "cc"), bcc = recipients(options, "bcc");
    std::string uri = "mailto:" + to;
    auto add = [&](const char *key, const std::string &v) {
        if (!v.empty())
            uri += (uri.find('?') == uri.npos ? "?" : "&") + std::string(key) + "=" + v;
    };
    add("cc", cc);
    add("bcc", bcc);
    add("subject", escape_mail(subject));
    add("body", escape_mail(body));
    validate_extra(uri.size() <= 100000, "Mailto URI too long");
    auto files = std::make_shared<std::vector<Attachment>>();
    Variant fds(g_variant_lookup_value(options, "attachment_fds", nullptr), g_variant_unref);
    if (fds) {
        validate_extra(g_variant_is_of_type(fds.get(), G_VARIANT_TYPE("ah")) &&
                           g_variant_n_children(fds.get()) <= 12,
                       "Invalid attachment list");
        GVariantIter it;
        int index;
        g_variant_iter_init(&it, fds.get());
        while (g_variant_iter_next(&it, "h", &index)) {
            desk::Fd fd(desk::Shared::extract(call, index));
            auto filename = fs::read_symlink(desk::descriptor_path(fd.n)).filename().string();
            if (filename.empty() || filename == "." || filename == ".." ||
                !g_utf8_validate(filename.c_str(), -1, nullptr))
                filename = "attachment";
            files->push_back({std::move(fd), filename});
        }
    }
    auto *handler = g_app_info_get_default_for_uri_scheme("mailto");
    desk::check(handler, "No Linux email handler");
    std::shared_ptr<GAppInfo> client(handler, g_object_unref);
    desk::check(g_app_info_supports_uris(handler), "Linux email handler does not accept URIs");
    extra_dialog(r, "Compose Linux email",
                 app + " wants to open a draft in " + g_app_info_get_display_name(handler) + ".\n\nTo: " + to +
                     "\nCc: " + cc + "\nBcc: " + bcc + "\nAttachments: " + std::to_string(files->size()),
                 "_Open");
    r.action = [this, files, client, uri, activation](std::string key, int code) mutable {
        if (code != GTK_RESPONSE_ACCEPT)
            return finish(key, 1);
        if (!files->empty()) {
            auto *id = g_app_info_get_id(client.get());
            desk::check(id && desk::desktop_id(id), "Missing mail handler identity");
            auto handler = docs_.work / "app-handlers" / id;
            auto dir = docs_.work / "run";
            if (fs::is_regular_file(handler))
                dir = desk::copies(docs_.work, desk::get(desk::load(handler), "app"));
            size_t left = 32 * 1024 * 1024;
            for (auto &file : *files) {
                auto data = read_extra_fd(file.fd.n, left);
                left -= data.size();
                auto path = desk::slot(dir, file.name);
                desk::save(path, data);
                auto file_uri = desk::take(g_filename_to_uri(path.c_str(), nullptr, nullptr));
                desk::check(!file_uri.empty(), "Attachment URI unavailable");
                uri +=
                    (uri.find('?') == uri.npos ? "?" : "&") + std::string("attachment=") + escape_mail(file_uri);
            }
        }
        GList item{uri.data(), nullptr, nullptr};
        Object<GAppLaunchContext> ctx(g_app_launch_context_new(), g_object_unref);
        if (!activation.empty())
            g_app_launch_context_setenv(ctx.get(), "XDG_ACTIVATION_TOKEN", activation.c_str());
        GError *error = nullptr;
        if (!g_app_info_launch_uris(client.get(), &item, ctx.get(), &error)) {
            if (error)
                g_error_free(error);
            return finish(key, 2);
        }
        finish(key, 0);
    };
}

// Restrict decoding to embedded PNG/JPEG, avoid auto-loading SVG or remote resources.
using WallImage = std::shared_ptr<GdkPixbuf>;
static constexpr size_t wallpaper_limit = 16 * 1024 * 1024;
static WallImage decode_wallpaper(const std::string &image)
{
    const char *format = nullptr;
    if (image.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0)
        format = "png";
    else if (image.compare(0, 3, "\xff\xd8\xff") == 0)
        format = "jpeg";
    validate_extra(format && image.size() <= wallpaper_limit, "Expected a PNG or JPEG wallpaper");
    Object<GdkPixbufLoader> loader(gdk_pixbuf_loader_new_with_type(format, nullptr), g_object_unref);
    desk::check(bool(loader), "No wallpaper decoder");
    bool rejected = false;
    g_signal_connect(loader.get(), "size-prepared",
                     G_CALLBACK(+[](GdkPixbufLoader *l, gint w, gint h, gpointer data) {
                         if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || int64_t(w) * h > 24000000) {
                             *static_cast<bool *>(data) = true;
                             gdk_pixbuf_loader_set_size(l, 1, 1);
                         }
                     }),
                     &rejected);
    auto ok = gdk_pixbuf_loader_write(loader.get(), reinterpret_cast<const guchar *>(image.data()), image.size(),
                                      nullptr);
    auto closed = gdk_pixbuf_loader_close(loader.get(), nullptr);
    auto *decoded = gdk_pixbuf_loader_get_pixbuf(loader.get());
    validate_extra(ok && closed && !rejected && decoded, "Wallpaper too large or invalid");
    return WallImage(GDK_PIXBUF(g_object_ref(decoded)), g_object_unref);
}

static void paint_wallpaper(GdkPixbuf *pix)
{
    auto *gdk = gdk_display_get_default();
    auto *display = gdk_x11_display_get_xdisplay(gdk);
    int screen = DefaultScreen(display);
    auto root = RootWindow(display, screen);
    int w = DisplayWidth(display, screen), h = DisplayHeight(display, screen),
        depth = DefaultDepth(display, screen);
    auto *visual = DefaultVisual(display, screen);
    desk::check(visual->c_class == TrueColor && visual->red_mask == 0xff0000 && visual->green_mask == 0xff00 &&
                    visual->blue_mask == 0xff && w > 0 && h > 0 && int64_t(w) * h <= 24000000,
                "Unsupported X11 visual");
    Object<GdkPixbuf> scaled(gdk_pixbuf_scale_simple(pix, w, h, GDK_INTERP_BILINEAR), g_object_unref);
    desk::check(bool(scaled), "Cannot scale wallpaper");
    auto destroy = [](XImage *img) { XDestroyImage(img); };
    std::unique_ptr<XImage, decltype(destroy)> image(
        XCreateImage(display, visual, depth, ZPixmap, 0, nullptr, w, h, 32, 0), destroy);
    desk::check(image && (image->data = static_cast<char *>(calloc(h, image->bytes_per_line))),
                "Cannot allocate X11 image");
    int step = gdk_pixbuf_get_n_channels(scaled.get());
    for (int y = 0; y < h; ++y) {
        auto *p = gdk_pixbuf_get_pixels(scaled.get()) + y * gdk_pixbuf_get_rowstride(scaled.get());
        for (int x = 0; x < w; ++x, p += step) {
            unsigned a = step == 4 ? p[3] : 255;
            XPutPixel(image.get(), x, y, ((p[0] * a / 255) << 16) | ((p[1] * a / 255) << 8) | (p[2] * a / 255));
        }
    }
    gdk_x11_display_error_trap_push(gdk);
    auto pm = XCreatePixmap(display, root, w, h, depth);
    XPutImage(display, pm, DefaultGC(display, screen), image.get(), 0, 0, 0, 0, w, h);
    XSetWindowBackgroundPixmap(display, root, pm);
    XClearWindow(display, root);
    XFreePixmap(display, pm);
    desk::check(!gdk_x11_display_error_trap_pop(gdk), "X11 refused wallpaper");
}
fs::path wallpaper_file() const { return docs_.work / "permission-data/flatpak-compat-wallpaper"; }
void restore_wallpaper()
{
    try {
        auto file = wallpaper_file();
        if (!fs::is_regular_file(fs::symlink_status(file)))
            return;
        desk::Fd fd(open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
        paint_wallpaper(decode_wallpaper(read_extra_fd(fd.n, wallpaper_limit)).get());
    } catch (const std::exception &e) {
        g_printerr("Wallpaper restore: %s\n", e.what());
    }
}
void set_wallpaper(Request &r, const std::string &app, std::string_view method, GVariant *params,
                   GVariant *options, GDBusMethodInvocation *call)
{
    auto target = string_option(options, "set-on");
    validate_extra(target.empty() || target == "background", "Only the Linux desktop background is supported");
    std::string bytes;
    if (method == "SetWallpaperFile") {
        int index;
        g_variant_get_child(params, 1, "h", &index);
        desk::Fd fd(desk::Shared::extract(call, index));
        bytes = read_extra_fd(fd.n, wallpaper_limit);
    } else {
        const char *uri;
        g_variant_get_child(params, 1, "&s", &uri);
        validate_extra((g_str_has_prefix(uri, "data:image/png;base64,") ||
                        g_str_has_prefix(uri, "data:image/jpeg;base64,")) &&
                           strlen(uri) <= wallpaper_limit * 4 / 3 + 32,
                       "Use an embedded image or SetWallpaperFile");
        gsize n = 0;
        GPtr<guchar, g_free> data(g_base64_decode(strchr(uri, ',') + 1, &n), g_free);
        validate_extra(data && n && n <= wallpaper_limit, "Invalid embedded image");
        bytes.assign(reinterpret_cast<const char *>(data.get()), n);
    }
    auto image = decode_wallpaper(bytes);
    extra_dialog(r, "Set Linux wallpaper", app + " wants to change the Linux desktop background.", "_Set");
    auto w = gdk_pixbuf_get_width(image.get()), h = gdk_pixbuf_get_height(image.get());
    auto ratio = std::min({1., 520. / w, 320. / h});
    Object<GdkPixbuf> preview(gdk_pixbuf_scale_simple(image.get(), std::max(1, int(w * ratio)),
                                                      std::max(1, int(h * ratio)), GDK_INTERP_BILINEAR),
                              g_object_unref);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(r.dialog))),
                      gtk_image_new_from_pixbuf(preview.get()));
    r.action = [this, image, bytes = std::make_shared<std::string>(std::move(bytes))](std::string key, int code) {
        if (code != GTK_RESPONSE_ACCEPT)
            return finish(key, 1);
        paint_wallpaper(image.get());
        desk::save(wallpaper_file(), *bytes);
        finish(key, 0);
    };
}
void extra_request(const char *sender, std::string_view iface, std::string_view method, GVariant *params,
                   GDBusMethodInvocation *call)
{
    auto app = desk::application(desk::identity(bus_, identities_, sender));
    if (app.empty())
        return fail(call, "NotAllowed", "Registered Flatpak required");
    const char *parent;
    g_variant_get_child(params, 0, "&s", &parent);
    Variant options(g_variant_get_child_value(params, iface == wallpaper ? 2 : 1), g_variant_unref);
    if (iface == wallpaper && method == "SetWallpaperURI") {
        const char *uri;
        g_variant_get_child(params, 1, "&s", &uri);
        if (g_ascii_strncasecmp(uri, "file:", 5) == 0)
            throw std::invalid_argument("Use SetWallpaperFile for local files");
    }
    auto key = create_request(sender, options.get(), call);
    if (key.empty())
        return;
    auto &r = requests_.at(key);
    try {
        if (iface == account)
            share_account(r, app, options.get());
        else if (iface == email)
            compose_email(r, app, options.get(), call);
        else
            set_wallpaper(r, app, method, params, options.get(), call);
        present(key, parent);
    } catch (...) {
        close_request(key);
        throw;
    }
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", key.c_str()));
}

// InputCapture v1. Use only an explicitly configured, already running desktop
// backend. Pin its unique bus name, and pass the EIS socket through, never read it.
struct CaptureGrant {
    std::string app, owner, request;
    guint caps = 0;
    bool granted = false, busy = false, eis = false;
    Object<GCancellable> cancel{nullptr, g_object_unref};
};
std::map<std::string, std::shared_ptr<CaptureGrant>> grants_;
std::string capture_backend_, capture_owner_;
guint capture_caps_ = 0, capture_registration_ = 0;
std::vector<guint> capture_signals_;
std::shared_ptr<int> capture_alive_ = std::make_shared<int>(0);

std::string backend_owner(const std::string &name)
{
    Variant r(g_dbus_connection_call_sync(bus_, dbus, dbus_path, dbus, "GetNameOwner",
                                          g_variant_new("(s)", name.c_str()), G_VARIANT_TYPE("(s)"),
                                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, nullptr, nullptr),
              g_variant_unref);
    if (!r)
        return {};
    const char *owner;
    g_variant_get(r.get(), "(&s)", &owner);
    return owner;
}
bool capture_methods(const std::string &owner)
{
    Variant r(g_dbus_connection_call_sync(bus_, owner.c_str(), desktop, "org.freedesktop.DBus.Introspectable",
                                          "Introspect", nullptr, G_VARIANT_TYPE("(s)"),
                                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr),
              g_variant_unref);
    if (!r)
        return false;
    const char *xml;
    g_variant_get(r.get(), "(&s)", &xml);
    InterfaceInfo node(g_dbus_node_info_new_for_xml(xml, nullptr), g_dbus_node_info_unref);
    auto *iface = node ? g_dbus_node_info_lookup_interface(node.get(), input_impl) : nullptr;
    if (!iface)
        return false;
    auto signature = [](GDBusArgInfo **args) {
        std::string result;
        for (; args && *args; ++args)
            result += (*args)->signature;
        return result;
    };
    auto match = [&](const char *name, const char *in, const char *out = "ua{sv}") {
        auto *m = g_dbus_interface_info_lookup_method(iface, name);
        return m && signature(m->in_args) == in && signature(m->out_args) == out;
    };
    return match("CreateSession", "oossa{sv}") && match("GetZones", "oosa{sv}") &&
           match("SetPointerBarriers", "oosa{sv}aa{sv}u") && match("Enable", "osa{sv}") &&
           match("Disable", "osa{sv}") && match("Release", "osa{sv}") && match("ConnectToEIS", "osa{sv}", "h");
}
void setup_capture(const std::string &name)
{
    if (!g_dbus_is_name(name.c_str()) || name.find("org.freedesktop.impl.portal.desktop.") != 0)
        throw std::invalid_argument("Expected an explicit desktop backend name");
    capture_backend_ = name;
    auto owner = backend_owner(name);
    if (!g_dbus_is_unique_name(owner.c_str()))
        return;
    auto identity = desk::identity(bus_, identities_, owner.c_str());
    std::error_code ec;
    if (identity.empty() || fs::exists(identity, ec) || ec ||
        fs::exists(identity.string() + ".flatpak-info", ec) || ec)
        return;
    Variant r(g_dbus_connection_call_sync(bus_, owner.c_str(), desktop, "org.freedesktop.DBus.Properties",
                                          "GetAll", g_variant_new("(s)", input_impl), G_VARIANT_TYPE("(a{sv})"),
                                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr),
              g_variant_unref);
    if (!r)
        return;
    Variant props(g_variant_get_child_value(r.get(), 0), g_variant_unref);
    guint version = 0, caps = 0;
    if (!g_variant_lookup(props.get(), "version", "u", &version) || !version ||
        !g_variant_lookup(props.get(), "SupportedCapabilities", "u", &caps) || !(caps & 7) ||
        !capture_methods(owner) || backend_owner(name) != owner)
        return;
    capture_owner_ = owner;
    capture_caps_ = caps & 7U;
    capture_registration_ = register_interface(desktop, input_capture);
    auto signal = +[](GDBusConnection *, const char *source, const char *path, const char *iface, const char *name,
                      GVariant *args, gpointer data) {
        auto *self = static_cast<Portal *>(data);
        if (self->capture_owner_ != source)
            return;
        if (!strcmp(iface, "org.freedesktop.impl.portal.Session")) {
            if (self->grants_.count(path))
                self->revoke_capture(path);
            return;
        }
        if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(oa{sv})")) ||
            (strcmp(name, "Disabled") && strcmp(name, "Activated") && strcmp(name, "Deactivated") &&
             strcmp(name, "ZonesChanged")))
            return;
        const char *id;
        g_variant_get_child(args, 0, "&o", &id);
        auto it = self->grants_.find(id);
        if (it != self->grants_.end() && it->second->granted)
            self->emit(it->second->owner.c_str(), desktop, input_capture, name, args);
    };
    capture_signals_.push_back(g_dbus_connection_signal_subscribe(bus_, owner.c_str(), input_impl, nullptr,
                                                                  desktop, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                                                  signal, this, nullptr));
    capture_signals_.push_back(
        g_dbus_connection_signal_subscribe(bus_, owner.c_str(), "org.freedesktop.impl.portal.Session", "Closed",
                                           nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, signal, this, nullptr));
}
void capture_owner_changed(const char *name, const char *old, const char *now)
{
    // The launcher's private bus exists before any optional compositor backend.
    // Permit late first registration, never a replacement after a verified owner goes away.
    if (capture_owner_.empty() && capture_backend_ == name && !*old && *now) {
        try {
            if (backend_owner(name) == now)
                setup_capture(name);
        } catch (const std::exception &e) {
            g_printerr("InputCapture unavailable: %s\n", e.what());
        }
        return;
    }
    if (capture_owner_.empty() || capture_owner_ != old || capture_owner_ == now ||
        (capture_backend_ != name && capture_owner_ != name))
        return;
    g_dbus_connection_unregister_object(bus_, capture_registration_);
    capture_registration_ = 0;
    capture_caps_ = 0;
    while (!grants_.empty())
        revoke_capture(grants_.begin()->first);
    capture_owner_.clear();
    capture_backend_.clear();
}
void revoke_capture(std::string path)
{
    if (auto it = grants_.find(path); it != grants_.end() && it->second->granted)
        emit(it->second->owner.c_str(), path.c_str(), session, "Closed", g_variant_new("(a{sv})", nullptr));
    close_session(path);
}
void backend_close(const std::string &path, const char *iface)
{
    if (!capture_owner_.empty())
        g_dbus_connection_call(bus_, capture_owner_.c_str(), path.c_str(), iface, "Close", nullptr, nullptr,
                               G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr, nullptr);
}
void release_capture(const std::string &path)
{
    auto it = grants_.find(path);
    if (it == grants_.end())
        return;
    auto grant = it->second;
    grants_.erase(it);
    if (grant->cancel)
        g_cancellable_cancel(grant->cancel.get());
    if (!grant->request.empty()) {
        if (grant->busy)
            backend_close(grant->request, "org.freedesktop.impl.portal.Request");
        finish(grant->request, 2);
    }
    if (grant->granted || grant->busy)
        backend_close(path, "org.freedesktop.impl.portal.Session");
}
void cancel_capture_request(const std::string &path)
{
    for (const auto &[key, grant] : grants_)
        if (grant->request == path) {
            revoke_capture(key);
            return;
        }
}
struct CaptureReply {
    Portal *portal;
    std::weak_ptr<int> alive;
    std::string path, method;
    std::shared_ptr<CaptureGrant> grant;
    Object<GDBusMethodInvocation> direct{nullptr, g_object_unref};
};
void capture_reply(CaptureReply &cb, GVariant *reply, GUnixFDList *fds)
{
    const auto &grant = cb.grant;
    auto it = grants_.find(cb.path);
    if (it == grants_.end() || it->second != grant) {
        if (cb.direct)
            fail(cb.direct.get(), "NotAllowed", "Capture session closed");
        return;
    }
    grant->busy = false;
    grant->cancel.reset();
    auto req = std::exchange(grant->request, {});
    if (cb.method == "ConnectToEIS") {
        gint index = -1;
        if (reply)
            g_variant_get(reply, "(h)", &index);
        try {
            desk::check(fds && index >= 0 && index < g_unix_fd_list_get_length(fds),
                        "Backend did not return a descriptor");
            desk::Fd fd(g_unix_fd_list_get(fds, index, nullptr));
            struct stat st {
            };
            desk::check(!fstat(fd.n, &st) && S_ISSOCK(st.st_mode), "Expected EIS socket");
            return_fd(cb.direct.get(), fd.n);
            grant->eis = true;
        } catch (const std::exception &e) {
            fail(cb.direct.get(), "Failed", e.what());
            revoke_capture(cb.path);
        }
        return;
    }
    guint status = 2;
    Variant values(nullptr, g_variant_unref);
    if (reply) {
        GVariant *dict;
        g_variant_get(reply, "(u@a{sv})", &status, &dict);
        values.reset(dict);
        if (status > 2)
            status = 2;
    }
    if (cb.direct) {
        if (status == 0)
            g_dbus_method_invocation_return_value(cb.direct.get(), nullptr);
        else {
            fail(cb.direct.get(), "Failed", "Capture backend rejected the operation");
            revoke_capture(cb.path);
        }
        return;
    }
    if (cb.method == "CreateSession") {
        guint caps = 0;
        if (status || !g_variant_lookup(values.get(), "capabilities", "u", &caps) || !caps ||
            (caps & ~grant->caps)) {
            backend_close(cb.path, "org.freedesktop.impl.portal.Session");
            close_session(cb.path);
            finish(req, status == 1 ? 1 : 2);
            return;
        }
        grant->caps = caps;
        grant->granted = true;
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "session_handle", g_variant_new_object_path(cb.path.c_str()));
        g_variant_builder_add(&b, "{sv}", "capabilities", g_variant_new_uint32(caps));
        finish(req, 0, g_variant_builder_end(&b));
    } else {
        finish(req, status, status ? nullptr : values.release());
        if (!reply)
            revoke_capture(cb.path);
    }
}
void forward_capture(const std::string &key, const std::string &method, GVariant *args,
                     GDBusMethodInvocation *direct = nullptr)
{
    auto grant = grants_.at(key);
    grant->busy = true;
    grant->cancel.reset(g_cancellable_new());
    auto *cb = new CaptureReply{this, capture_alive_, key, method, grant};
    if (direct)
        cb->direct.reset(G_DBUS_METHOD_INVOCATION(g_object_ref(direct)));
    g_dbus_connection_call_with_unix_fd_list(
        bus_, capture_owner_.c_str(), desktop, input_impl, method.c_str(), args,
        method == "ConnectToEIS" ? G_VARIANT_TYPE("(h)") : G_VARIANT_TYPE("(ua{sv})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, method == "CreateSession" ? 120000 : 6000, nullptr, grant->cancel.get(),
        +[](GObject *bus, GAsyncResult *result, gpointer data) {
            std::unique_ptr<CaptureReply> cb(static_cast<CaptureReply *>(data));
            GUnixFDList *fd_list = nullptr;
            Variant reply(
                g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(bus), &fd_list, result, nullptr),
                g_variant_unref);
            Object<GUnixFDList> fds(fd_list, g_object_unref);
            if (!cb->alive.expired())
                cb->portal->capture_reply(*cb, reply.get(), fds.get());
        },
        cb);
}

void capture_request(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    auto app = desk::application(desk::identity(bus_, identities_, sender));
    if (app.empty() || capture_owner_.empty())
        return fail(call, "NotAllowed", "Registered Flatpak and Linux input capture backend required");
    Variant options(g_variant_get_child_value(params, 1), g_variant_unref);
    const char *arg = nullptr;
    if (method == "CreateSession") {
        g_variant_get_child(params, 0, "&s", &arg);
        guint caps;
        validate_extra(g_variant_lookup(options.get(), "capabilities", "u", &caps) && caps &&
                           !(caps & ~capture_caps_),
                       "Unsupported input capabilities");
        std::string parent(arg);
        auto path = handle("session", sender, token(options.get(), "session_handle_token"));
        if (sessions_.count(path))
            return fail(call, "Exists", "Session already exists");
        auto key = create_request(sender, options.get(), call);
        if (key.empty())
            return;
        try {
            auto grant = std::make_shared<CaptureGrant>();
            grant->app = app;
            grant->owner = sender;
            grant->caps = caps;
            grant->request = key;
            sessions_.emplace(path, Session{sender, register_interface(path, session)});
            grants_.emplace(path, grant);
            auto &r = requests_.at(key);
            auto devices = std::string(caps & 1 ? " keyboard" : "") + (caps & 2 ? " pointer" : "") +
                           (caps & 4 ? " touchscreen" : "");
            extra_dialog(r, "Authorize Linux input capture",
                         app + " requests access to Linux desktop input:" + devices +
                             ".\nThe desktop backend controls when capture is active.",
                         "_Allow");
            r.action = [this, path, parent, app, caps](std::string key, int code) {
                if (code != GTK_RESPONSE_ACCEPT)
                    return finish(key, 1);
                auto &r = requests_.at(key);
                if (grants_.at(path)->busy)
                    return;
                gtk_widget_hide(r.dialog);
                GVariantBuilder opts;
                g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
                g_variant_builder_add(&opts, "{sv}", "capabilities", g_variant_new_uint32(caps));
                forward_capture(
                    path, "CreateSession",
                    g_variant_new("(oossa{sv})", key.c_str(), path.c_str(), app.c_str(), parent.c_str(), &opts));
            };
            present(key, parent.c_str());
        } catch (...) {
            close_request(key);
            throw;
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", key.c_str()));
        return;
    }
    g_variant_get_child(params, 0, "&o", &arg);
    std::string path(arg);
    auto it = grants_.find(path);
    if (it == grants_.end() || !it->second->granted || it->second->owner != sender || it->second->app != app)
        return denied(call);
    auto &grant = *it->second;
    if (grant.busy)
        return fail(call, "Failed", "An input capture operation is pending");
    if (method == "GetZones" || method == "SetPointerBarriers") {
        Variant barriers(nullptr, g_variant_unref);
        guint zone = 0;
        if (method == "SetPointerBarriers") {
            barriers.reset(g_variant_get_child_value(params, 2));
            g_variant_get_child(params, 3, "u", &zone);
            validate_extra((grant.caps & 2) && g_variant_n_children(barriers.get()) <= 1024,
                           "Invalid pointer barrier request");
            std::set<guint> ids;
            for (gsize i = 0; i < g_variant_n_children(barriers.get()); ++i) {
                Variant b(g_variant_get_child_value(barriers.get(), i), g_variant_unref);
                guint id;
                gint x1, y1, x2, y2;
                validate_extra(g_variant_lookup(b.get(), "barrier_id", "u", &id) && id && ids.insert(id).second &&
                                   g_variant_lookup(b.get(), "position", "(iiii)", &x1, &y1, &x2, &y2) &&
                                   (x1 == x2 || y1 == y2),
                               "Invalid pointer barrier");
            }
        }
        auto req = create_request(sender, options.get(), call);
        if (req.empty())
            return;
        grant.request = req;
        auto *args = barriers ? g_variant_new("(oosa{sv}@aa{sv}u)", req.c_str(), path.c_str(), app.c_str(),
                                              nullptr, barriers.release(), zone)
                              : g_variant_new("(oosa{sv})", req.c_str(), path.c_str(), app.c_str(), nullptr);
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
        forward_capture(path, std::string(method), args);
        return;
    }
    if ((method == "Enable" && !grant.eis) || (method == "ConnectToEIS" && grant.eis))
        return fail(call, "NotAllowed", "Connect to EIS exactly once before enabling input capture");
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    if (method == "Release") {
        guint activation;
        double x, y;
        if (g_variant_lookup(options.get(), "activation_id", "u", &activation))
            g_variant_builder_add(&opts, "{sv}", "activation_id", g_variant_new_uint32(activation));
        if (g_variant_lookup(options.get(), "cursor_position", "(dd)", &x, &y))
            g_variant_builder_add(&opts, "{sv}", "cursor_position", g_variant_new("(dd)", x, y));
    }
    forward_capture(path, std::string(method), g_variant_new("(osa{sv})", path.c_str(), app.c_str(), &opts), call);
}
