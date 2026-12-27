// Additional GTK requests served on the same session connection as OpenURI.
void present(const std::string &path, const char *parent)
{
    auto &r = requests_.at(path);
    parent_window(r.dialog, parent);
    g_object_set_data_full(G_OBJECT(r.dialog), "fpc-request", g_strdup(path.c_str()), g_free);
    g_signal_connect(r.dialog, "response", G_CALLBACK(+[](GtkDialog *d, int code, gpointer data) {
                         auto *self = static_cast<Portal *>(data);
                         std::string path =
                             static_cast<const char *>(g_object_get_data(G_OBJECT(d), "fpc-request"));
                         try {
                             auto action = self->requests_.at(path).action;
                             action(path, code);
                         } catch (const std::exception &e) {
                             g_printerr("Portal response: %s\n", e.what());
                             self->finish(path, 2);
                         }
                     }),
                     this);
    gtk_widget_show_all(r.dialog);
    gtk_window_present(GTK_WINDOW(r.dialog));
}
void screenshot_request(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    auto *root = gdk_get_default_root_window();
    const char *parent;
    g_variant_get_child(params, 0, "&s", &parent);
    Variant opts(g_variant_get_child_value(params, 1), g_variant_unref);
    guint target = 1;
    g_variant_lookup(opts.get(), "target", "u", &target);
    if (!root || target != 1) {
        fail(call, "NotSupported", "Only the full Linux desktop is available");
        return;
    }
    auto path = create_request(sender, opts.get(), call);
    if (path.empty())
        return;
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
    auto *captured =
        gdk_pixbuf_get_from_window(root, 0, 0, gdk_window_get_width(root), gdk_window_get_height(root));
    if (!captured) {
        finish(path, 2);
        return;
    }
    auto image = std::shared_ptr<GdkPixbuf>(captured, g_object_unref);
    bool picking = method == "PickColor";
    auto &r = requests_.at(path);
    r.dialog =
        gtk_dialog_new_with_buttons(picking ? "Pick a Linux desktop color" : "Share Linux desktop screenshot",
                                    nullptr, GTK_DIALOG_MODAL, "_Cancel", GTK_RESPONSE_CANCEL, nullptr);
    if (!picking)
        gtk_dialog_add_button(GTK_DIALOG(r.dialog), "_Share", GTK_RESPONSE_ACCEPT);
    int w = gdk_pixbuf_get_width(image.get()), h = gdk_pixbuf_get_height(image.get());
    auto ratio = std::min({1., 680. / w, 480. / h});
    int width = std::max(1, int(w * ratio)), height = std::max(1, int(h * ratio));
    Object<GdkPixbuf> scaled(gdk_pixbuf_scale_simple(image.get(), width, height, GDK_INTERP_BILINEAR),
                             g_object_unref);
    auto *box = gtk_event_box_new();
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_container_add(GTK_CONTAINER(box), gtk_image_new_from_pixbuf(scaled.get()));
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(r.dialog))), box);
    if (picking) {
        g_signal_connect(box, "button-press-event",
                         G_CALLBACK(+[](GtkWidget *widget, GdkEventButton *ev, gpointer dlg) -> gboolean {
                             if (ev->button == 1) {
                                 g_object_set_data(G_OBJECT(widget), "x", GINT_TO_POINTER(int(ev->x)));
                                 g_object_set_data(G_OBJECT(widget), "y", GINT_TO_POINTER(int(ev->y)));
                                 gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
                             }
                             return true;
                         }),
                         r.dialog);
    }
    r.action = [=](std::string key, int code) {
        if (code != GTK_RESPONSE_ACCEPT) {
            finish(key, 1);
            return;
        }
        GVariant *result;
        if (picking) {
            int x = std::clamp(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "x")) * w / width, 0, w - 1);
            int y = std::clamp(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "y")) * h / height, 0, h - 1);
            auto *pixel = gdk_pixbuf_get_pixels(image.get()) + y * gdk_pixbuf_get_rowstride(image.get()) +
                          x * gdk_pixbuf_get_n_channels(image.get());
            result = g_variant_new("(ddd)", pixel[0] / 255., pixel[1] / 255., pixel[2] / 255.);
        } else {
            auto p = file_root_ / ("screenshot-" + desk::take(g_uuid_string_random()) + ".png");
            GError *error = nullptr;
            gchar *png = nullptr;
            gsize n;
            gdk_pixbuf_save_to_buffer(image.get(), &png, &n, "png", &error, nullptr);
            desk::success(error);
            CString bytes(png, g_free);
            desk::save(p, std::string(png, n));
            result = g_variant_new_string(desk::take(g_filename_to_uri(p.c_str(), nullptr, nullptr)).c_str());
        }
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", picking ? "color" : "uri", result);
        finish(key, 0, g_variant_builder_end(&b));
    };
    present(path, parent);
}

struct Approval {
    std::string app, name, png, target;
    gint64 expires;
};
std::map<std::string, Approval> approvals_;
void launcher_request(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    const auto app = desk::application(desk::identity(bus_, identities_, sender));
    if (app.empty() || !fs::is_regular_file(docs_.work / "app-handlers" / (app + ".desktop")) ||
        method == "RequestInstallToken") {
        fail(call, "NotAllowed", "A registered application and confirmation are required");
        return;
    }
    const auto base = docs_.work / "permission-data/dynamic";
    auto now = g_get_monotonic_time();
    for (auto it = approvals_.begin(); it != approvals_.end();) {
        if (it->second.expires <= now)
            it = approvals_.erase(it);
        else
            ++it;
    }
    if (method == "PrepareInstall") {
        const char *parent, *name;
        g_variant_get_child(params, 0, "&s", &parent);
        g_variant_get_child(params, 1, "&s", &name);
        GVariant *value;
        g_variant_get_child(params, 2, "v", &value);
        Variant serialized(value, g_variant_unref);
        Variant options(g_variant_get_child_value(params, 3), g_variant_unref);
        guint type = 1;
        gboolean editable = true;
        g_variant_lookup(options.get(), "launcher_type", "u", &type);
        g_variant_lookup(options.get(), "editable_name", "b", &editable);
        std::string target = type == 2 ? desk::text(options.get(), "target") : "";
        if (type == 2) {
            GPtr<GUri, g_uri_unref> uri(g_uri_parse(target.c_str(), G_URI_FLAGS_NONE, nullptr), g_uri_unref);
            if (!uri || !g_uri_get_host(uri.get()) ||
                (!g_str_has_prefix(target.c_str(), "https://") && !g_str_has_prefix(target.c_str(), "http://")) ||
                target.find_first_of("\t\r\n ") != std::string::npos)
                throw std::invalid_argument("Invalid web target");
        }
        if ((type != 1 && type != 2) || !*name || g_utf8_strlen(name, -1) > 120 || strpbrk(name, "\r\n"))
            throw std::invalid_argument("Invalid launcher name or type");
        Object<GIcon> icon(g_icon_deserialize(serialized.get()), g_object_unref);
        if (!icon || !G_IS_BYTES_ICON(icon.get()))
            throw std::invalid_argument("PNG bytes required");
        auto *bytes = g_bytes_icon_get_bytes(G_BYTES_ICON(icon.get()));
        gsize n;
        auto *raw = static_cast<const char *>(g_bytes_get_data(bytes, &n));
        auto image = desk::png_icon(bytes, 48);
        if (!image)
            throw std::invalid_argument("Invalid PNG data");
        auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        auto &r = requests_.at(path);
        r.dialog = gtk_dialog_new_with_buttons("Install a Linux launcher", nullptr, GTK_DIALOG_MODAL, "_Cancel",
                                               GTK_RESPONSE_CANCEL, "_Install", GTK_RESPONSE_ACCEPT, nullptr);
        auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(r.dialog)));
        gtk_container_set_border_width(GTK_CONTAINER(box), 12);
        gtk_box_set_spacing(box, 8);
        gtk_container_add(GTK_CONTAINER(box), gtk_image_new_from_pixbuf(image.get()));
        gtk_container_add(GTK_CONTAINER(box), gtk_label_new(app.c_str()));
        if (!target.empty()) {
            auto *label = gtk_label_new(target.c_str());
            gtk_label_set_max_width_chars(GTK_LABEL(label), 55);
            gtk_label_set_line_wrap(GTK_LABEL(label), true);
            gtk_container_add(GTK_CONTAINER(box), label);
        }
        auto *field = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_max_length(field, 120);
        gtk_entry_set_text(field, name);
        gtk_editable_set_editable(GTK_EDITABLE(field), editable);
        gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(field));
        r.action = [this, app, target, field, png = std::string(raw, n),
                    icon = std::shared_ptr<GVariant>(serialized.release(), g_variant_unref)](std::string path,
                                                                                             int code) {
            if (code != GTK_RESPONSE_ACCEPT) {
                finish(path, 1);
                return;
            }
            std::string label = gtk_entry_get_text(field);
            desk::check(!label.empty() && label.find_first_not_of(" \t") != std::string::npos &&
                            approvals_.size() < 64,
                        "Invalid name or too many approvals");
            auto key = desk::take(g_uuid_string_random());
            approvals_[key] = {app, label, png, target, g_get_monotonic_time() + 300000000};
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&b, "{sv}", "token", g_variant_new_string(key.c_str()));
            g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(label.c_str()));
            g_variant_builder_add(&b, "{sv}", "icon", g_variant_new_variant(icon.get()));
            finish(path, 0, g_variant_builder_end(&b));
        };
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        present(path, parent);
        return;
    }
    const char *name;
    g_variant_get_child(params, method == "Install" ? 1 : 0, "&s", &name);
    std::string id = name;
    if (!desk::desktop_id(id) || id.size() > 200 || id.find(app + ".") != 0 || id == app + ".desktop")
        throw std::invalid_argument("Invalid launcher ID");
    auto entry = base / "applications" / id, icon = base / "icons" / (id + ".png");
    GVariant *result = nullptr;
    if (method == "Install") {
        const char *key, *payload;
        g_variant_get_child(params, 0, "&s", &key);
        g_variant_get_child(params, 2, "&s", &payload);
        auto it = approvals_.find(key);
        if (it == approvals_.end() || it->second.app != app) {
            fail(call, "NotAllowed", "No confirmed launcher");
            return;
        }
        auto &approved = it->second;
        desk::Key k(g_key_file_new(), g_key_file_unref);
        if (!g_key_file_load_from_data(k.get(), payload, -1, G_KEY_FILE_NONE, nullptr) ||
            desk::field(k, "Type") != "Application")
            throw std::invalid_argument("Invalid desktop entry");
        gchar **v = nullptr;
        if (!g_shell_parse_argv(desk::field(k, "Exec").c_str(), nullptr, &v, nullptr))
            throw std::invalid_argument("Missing executable");
        GPtr<char *, g_strfreev> words(v, g_strfreev);
        desk::Args args;
        for (int i = 1; v[i]; ++i) {
            std::string word = v[i];
            if (word == "%f" || word == "%u" || word == "%F" || word == "%U")
                continue;
            size_t pos = 0;
            while ((pos = word.find("%%", pos)) != std::string::npos)
                word.erase(pos++, 1);
            args.push_back(word);
        }
        if (!approved.target.empty() && std::find(args.begin(), args.end(), approved.target) == args.end())
            args.push_back(approved.target);
        auto json = desk::record();
        desk::put(json, "arguments", args);
        k.reset(g_key_file_new());
        auto set = [&](const char *key, const std::string &value) {
            g_key_file_set_string(k.get(), desk::entry, key, value.c_str());
        };
        set("Type", "Application");
        set("Name", approved.name);
        set("Icon", icon);
        set("Terminal", "false");
        auto helper = docs_.work / "broker/flatpak-compat-desktop";
        set("Exec", desk::take(g_shell_quote(helper.c_str())) + " --work " +
                        desk::take(g_shell_quote(docs_.work.c_str())) + " dynamic " + id);
        set("X-FPC-Application", app);
        set("X-FPC-Arguments", json_object_to_json_string(json_object_object_get(json.get(), "arguments")));
        desk::save(icon, approved.png);
        desk::save(entry, desk::take(g_key_file_to_data(k.get(), nullptr, nullptr)));
        approvals_.erase(it);
    } else if (method == "Uninstall") {
        fs::remove(entry);
        fs::remove(icon);
    } else if (method == "GetDesktopEntry") {
        auto k = desk::keyfile(entry);
        result = g_variant_new("(s)", desk::take(g_key_file_to_data(k.get(), nullptr, nullptr)).c_str());
    } else if (method == "GetIcon") {
        desk::check(fs::exists(entry) && fs::file_size(icon) <= 2097152, "No icon");
        int w, h;
        desk::check(gdk_pixbuf_get_file_info(icon.c_str(), &w, &h), "Invalid icon");
        gchar *data = nullptr;
        gsize n;
        desk::check(g_file_get_contents(icon.c_str(), &data, &n, nullptr), "Missing icon");
        GPtr<GBytes, g_bytes_unref> bytes(g_bytes_new_take(data, n), g_bytes_unref);
        Object<GIcon> image(g_bytes_icon_new(bytes.get()), g_object_unref);
        Variant v(g_icon_serialize(image.get()), g_variant_unref);
        result = g_variant_new("(vsu)", v.get(), "png", guint(std::max(w, h)));
    } else {
        Object<GDesktopAppInfo> info(g_desktop_app_info_new_from_filename(entry.c_str()), g_object_unref);
        desk::check(info && g_app_info_launch(G_APP_INFO(info.get()), nullptr, nullptr, nullptr),
                    "Cannot start launcher");
    }
    g_dbus_method_invocation_return_value(call, result);
}

struct ShortcutSession {
    std::string app, request;
    desk::Json bindings = desk::record();
    bool attempted = false;
};
using Combo = std::pair<unsigned, unsigned>;
using Binding = std::pair<std::string, std::string>;
std::map<std::string, ShortcutSession> shortcuts_;
std::map<Combo, Binding> grabs_;
std::map<unsigned, Binding> pressed_;
std::vector<unsigned> locks_{0};
unsigned lock_mask_ = 0;
bool shortcut_filter_ = false;
static GdkFilterReturn shortcut_filter(GdkXEvent *event, GdkEvent *, gpointer data)
{
    auto *x = static_cast<XEvent *>(event);
    if (x->type != KeyPress && x->type != KeyRelease)
        return GDK_FILTER_CONTINUE;
    auto &self = *static_cast<Portal *>(data);
    auto code = x->xkey.keycode;
    Binding binding;
    if (x->type == KeyPress) {
        auto it = self.grabs_.find({code, x->xkey.state & 255 & ~self.lock_mask_});
        if (it == self.grabs_.end())
            return GDK_FILTER_CONTINUE;
        if (self.pressed_.count(code))
            return GDK_FILTER_REMOVE;
        self.pressed_[code] = binding = it->second;
    } else {
        auto it = self.pressed_.find(code);
        if (it == self.pressed_.end())
            return GDK_FILTER_CONTINUE;
        binding = it->second;
        self.pressed_.erase(it);
    }
    auto it = self.sessions_.find(binding.first);
    if (it != self.sessions_.end())
        self.emit(it->second.sender.c_str(), desktop, shortcuts, x->type == KeyPress ? "Activated" : "Deactivated",
                  g_variant_new("(osta{sv})", binding.first.c_str(), binding.second.c_str(), guint64(x->xkey.time),
                                nullptr));
    return GDK_FILTER_REMOVE;
}
void setup_shortcuts()
{
    if (!display_)
        return;
    XModifierKeymap *map = XGetModifierMapping(display_);
    if (!map)
        return;
    for (int i = 0; i < 8; ++i) {
        auto *keys = map->modifiermap + i * map->max_keypermod;
        for (auto sym : {XK_Caps_Lock, XK_Num_Lock, XK_Scroll_Lock}) {
            auto code = XKeysymToKeycode(display_, sym);
            if (!code || std::find(keys, keys + map->max_keypermod, code) == keys + map->max_keypermod)
                continue;
            lock_mask_ |= 1U << i;
            auto prev = locks_;
            for (auto mask : prev)
                locks_.push_back(mask | (1U << i));
            break;
        }
    }
    XFreeModifiermap(map);
    gdk_window_add_filter(nullptr, shortcut_filter, this);
    shortcut_filter_ = true;
    registrations_.push_back(register_interface(desktop, shortcuts));
}
void ungrab(const Combo &key)
{
    for (auto mask : locks_)
        XUngrabKey(display_, key.first, key.second | mask, DefaultRootWindow(display_));
    XFlush(display_);
}
void release_shortcuts(const std::string &path)
{
    auto it = shortcuts_.find(path);
    if (it == shortcuts_.end())
        return;
    if (!it->second.request.empty())
        close_request(it->second.request);
    for (auto g = grabs_.begin(); g != grabs_.end();) {
        if (g->second.first == path) {
            ungrab(g->first);
            g = grabs_.erase(g);
        } else
            ++g;
    }
    for (auto p = pressed_.begin(); p != pressed_.end();) {
        if (p->second.first == path)
            p = pressed_.erase(p);
        else
            ++p;
    }
    shortcuts_.erase(it);
}
std::string grab(const Binding &binding, std::string trigger)
{
    std::string prefix;
    size_t pos;
    while ((pos = trigger.find('+')) != std::string::npos) {
        auto name = desk::take(g_ascii_strup(trigger.c_str(), pos));
        if (name == "CTRL" || name == "CONTROL")
            prefix += "<Control>";
        else if (name == "LOGO" || name == "SUPER")
            prefix += "<Super>";
        else if (name == "SHIFT" || name == "ALT")
            prefix += "<" + name + ">";
        else
            return {};
        trigger.erase(0, pos + 1);
    }
    guint sym;
    GdkModifierType mods;
    gtk_accelerator_parse((prefix + trigger).c_str(), &sym, &mods);
    if (!sym || !gtk_accelerator_valid(sym, mods))
        return {};
    unsigned native = mods & (ShiftMask | ControlMask | Mod1Mask | Mod4Mask);
    if (mods & GDK_SUPER_MASK)
        native |= Mod4Mask;
    if (native == (ControlMask | Mod1Mask) && sym >= XK_F1 && sym <= XK_F12)
        return {};
    Combo key{XKeysymToKeycode(display_, sym), native};
    if (!key.first || grabs_.count(key))
        return {};
    auto *d = gdk_display_get_default();
    gdk_x11_display_error_trap_push(d);
    for (auto mask : locks_)
        XGrabKey(display_, key.first, native | mask, DefaultRootWindow(display_), false, GrabModeAsync,
                 GrabModeAsync);
    if (gdk_x11_display_error_trap_pop(d)) {
        ungrab(key);
        return {};
    }
    grabs_[key] = binding;
    return desk::take(gtk_accelerator_get_label(sym, mods));
}
static GVariant *shortcut_result(const desk::Json &bindings)
{
    GVariantBuilder result, entries;
    g_variant_builder_init(&result, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_init(&entries, G_VARIANT_TYPE("a(sa{sv})"));
    json_object_object_foreach(bindings.get(), id, item)
    {
        auto *description = json_object_object_get(item, "description"),
             *label = json_object_object_get(item, "label");
        if (!json_object_is_type(description, json_type_string) || !json_object_is_type(label, json_type_string))
            continue;
        GVariantBuilder entry;
        g_variant_builder_init(&entry, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&entry, "{sv}", "description",
                              g_variant_new_string(json_object_get_string(description)));
        g_variant_builder_add(&entry, "{sv}", "trigger_description",
                              g_variant_new_string(json_object_get_string(label)));
        g_variant_builder_add(&entries, "(sa{sv})", id, &entry);
    }
    g_variant_builder_add(&result, "{sv}", "shortcuts", g_variant_builder_end(&entries));
    return g_variant_builder_end(&result);
}
void shortcut_request(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    Variant opts(g_variant_get_child_value(params, g_variant_n_children(params) - 1), g_variant_unref);
    if (method == "CreateSession") {
        auto app = desk::application(desk::identity(bus_, identities_, sender));
        if (app.empty()) {
            fail(call, "NotAllowed", "Registered Flatpak required");
            return;
        }
        auto path = handle("session", sender, token(opts.get(), "session_handle_token"));
        if (sessions_.count(path)) {
            fail(call, "Exists", "Session already exists");
            return;
        }
        auto req = create_request(sender, opts.get(), call);
        if (req.empty())
            return;
        sessions_.emplace(path, Session{sender, register_interface(path, session)});
        auto &s = shortcuts_[path];
        s.app = app;
        auto data = docs_.work / "permission-data/shortcuts" / app;
        try {
            if (fs::exists(data)) {
                auto j = desk::load(data);
                if (json_object_is_type(j.get(), json_type_object))
                    s.bindings = std::move(j);
            }
        } catch (const std::exception &e) {
            g_printerr("Shortcut settings: %s\n", e.what());
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "session_handle", g_variant_new_string(path.c_str()));
        finish(req, 0, g_variant_builder_end(&b));
        return;
    }
    const char *obj;
    g_variant_get_child(params, 0, "&o", &obj);
    std::string path = obj;
    if (!shortcuts_.count(path) || sessions_.at(path).sender != sender) {
        fail(call, "NotAllowed", "Invalid shortcut session");
        return;
    }
    auto &s = shortcuts_.at(path);
    if (method == "BindShortcuts" && s.attempted) {
        fail(call, "Failed", "Already bound");
        return;
    }
    auto req = create_request(sender, opts.get(), call);
    if (req.empty())
        return;
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
    if (method == "ListShortcuts") {
        finish(req, 0, shortcut_result(s.bindings));
        return;
    }
    s.attempted = true;
    s.request = req;
    Variant items(g_variant_get_child_value(params, 1), g_variant_unref);
    auto n = g_variant_n_children(items.get());
    if (n > 24) {
        finish(req, 2);
        return;
    }
    if (!n) {
        s.bindings = desk::record();
        finish(req, 0, shortcut_result(s.bindings));
        return;
    }
    auto &r = requests_.at(req);
    r.dialog = gtk_dialog_new_with_buttons("Global shortcuts", nullptr, GTK_DIALOG_MODAL, "_Cancel",
                                           GTK_RESPONSE_CANCEL, "_Bind", GTK_RESPONSE_ACCEPT, nullptr);
    auto *area = gtk_dialog_get_content_area(GTK_DIALOG(r.dialog));
    gtk_container_set_border_width(GTK_CONTAINER(area), 12);
    gtk_container_add(GTK_CONTAINER(area), gtk_label_new(s.app.c_str()));
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 390, std::min<int>(390, n * 65 + 20));
    gtk_container_add(GTK_CONTAINER(area), scroll);
    auto *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_add(GTK_CONTAINER(scroll), box);
    std::map<std::string, std::pair<std::string, GtkWidget *>> entries;
    for (gsize i = 0; i < n; ++i) {
        GVariant *spec;
        const char *key, *description, *trigger = "";
        g_variant_get_child(items.get(), i, "(&s@a{sv})", &key, &spec);
        Variant detail(spec, g_variant_unref);
        if (!*key || entries.count(key)) {
            finish(req, 2);
            return;
        }
        if (!g_variant_lookup(spec, "description", "&s", &description))
            description = key;
        g_variant_lookup(spec, "preferred_trigger", "&s", &trigger);
        auto *stored = json_object_object_get(s.bindings.get(), key);
        if (stored) {
            auto *t = json_object_object_get(stored, "trigger");
            if (json_object_is_type(t, json_type_string))
                trigger = json_object_get_string(t);
        }
        auto *field = gtk_entry_new();
        gtk_entry_set_max_length(GTK_ENTRY(field), 64);
        gtk_entry_set_text(GTK_ENTRY(field), trigger);
        gtk_container_add(GTK_CONTAINER(box), gtk_label_new(description));
        gtk_container_add(GTK_CONTAINER(box), field);
        entries[key] = {description, field};
    }
    s.bindings = desk::record();
    r.action = [this, path, entries](std::string req, int code) {
        auto &s = shortcuts_.at(path);
        s.request.clear();
        if (code != GTK_RESPONSE_ACCEPT) {
            finish(req, 1);
            return;
        }
        for (auto &[id, pair] : entries) {
            std::string trigger = gtk_entry_get_text(GTK_ENTRY(pair.second));
            auto label = grab({path, id}, trigger);
            if (label.empty())
                continue;
            auto item = desk::record();
            desk::put(item, "description", pair.first);
            desk::put(item, "trigger", trigger);
            desk::put(item, "label", label);
            json_object_object_add(s.bindings.get(), id.c_str(), item.release());
        }
        if (json_object_object_length(s.bindings.get()))
            desk::save(docs_.work / "permission-data/shortcuts" / s.app, s.bindings);
        finish(req, 0, shortcut_result(s.bindings));
    };
    const char *parent;
    g_variant_get_child(params, 2, "&s", &parent);
    present(req, parent);
}
