// One private graph per approved Linux desktop capture.
struct Source {
    std::string label;
    int w = 0, h = 0;
    Window window = 0;
};
// Keep ownership of each graph helper on the spawning thread. Some PRoot
// versions leave zombies when the GLib child watcher waits from another thread.
struct MediaHelper {
    GPid pid = 0;
    bool running()
    {
        if (pid <= 0)
            return false;
        pid_t r;
        do {
            r = waitpid(pid, nullptr, WNOHANG);
        } while (r < 0 && errno == EINTR);
        if (r == 0)
            return true;
        g_spawn_close_pid(pid);
        pid = 0;
        return false;
    }
    ~MediaHelper()
    {
        if (running()) {
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
            }
            g_spawn_close_pid(pid);
        }
    }
};
struct Capture {
    std::string key, owner, request;
    bool remote = false, camera = false, clipboard = false, started = false, linked = false, selected = false,
         query = false;
    guint devices = 0, types = 0, cursor = 0, node = 0, timer = 0;
    std::set<unsigned> keys, buttons;
    std::array<double, 2> scroll{};
    Source source;
    fs::path dir;
    gint64 deadline = 0;
    std::vector<std::unique_ptr<MediaHelper>> processes;
    ~Capture()
    {
        if (timer)
            g_source_remove(timer);
        while (!processes.empty())
            processes.pop_back();
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
};
using Stream = std::shared_ptr<Capture>;
struct StreamCallback {
    Portal *self;
    std::weak_ptr<Capture> stream;
};
std::map<std::string, Stream> streams_;
fs::path pipewire_, camera_, media_status_;
guint devices_ = 0, sources_ = 1, power_poll_ = 0;
std::optional<bool> android_power_;
bool polling_ = false;
std::string input_session_, clipboard_session_;

// Desktop integration and clipboard-only sessions also run on minimal X11
// systems without the optional XTest client library.
struct XTestApi {
    struct Close {
        void operator()(void *p) const { dlclose(p); }
    };
    std::unique_ptr<void, Close> library;
    decltype(&::XTestQueryExtension) QueryExtension = nullptr;
    decltype(&::XTestFakeKeyEvent) FakeKeyEvent = nullptr;
    decltype(&::XTestFakeButtonEvent) FakeButtonEvent = nullptr;
    decltype(&::XTestFakeMotionEvent) FakeMotionEvent = nullptr;
    bool available(Display *display)
    {
        if (!display)
            return false;
        library.reset(dlopen("libXtst.so.6", RTLD_NOW | RTLD_LOCAL));
        if (!library)
            return false;
        QueryExtension = reinterpret_cast<decltype(QueryExtension)>(dlsym(library.get(), "XTestQueryExtension"));
        FakeKeyEvent = reinterpret_cast<decltype(FakeKeyEvent)>(dlsym(library.get(), "XTestFakeKeyEvent"));
        FakeButtonEvent =
            reinterpret_cast<decltype(FakeButtonEvent)>(dlsym(library.get(), "XTestFakeButtonEvent"));
        FakeMotionEvent =
            reinterpret_cast<decltype(FakeMotionEvent)>(dlsym(library.get(), "XTestFakeMotionEvent"));
        int a, b, c, d;
        return QueryExtension && FakeKeyEvent && FakeButtonEvent && FakeMotionEvent &&
               QueryExtension(display, &a, &b, &c, &d);
    }
} xtest_;
void update_power()
{
    if (polling_)
        return;
    // Query directly to avoid creating a new helper on each status poll.
    polling_ = true;
    Object<GTask> task(g_task_new(
                           nullptr, nullptr,
                           +[](GObject *, GAsyncResult *result, gpointer data) {
                               auto *self = static_cast<Portal *>(data);
                               self->polling_ = false;
                               auto before = self->power_saving();
                               int value = g_task_propagate_int(G_TASK(result), nullptr);
                               if (value < 0)
                                   self->android_power_.reset();
                               else
                                   self->android_power_ = bool(value);
                               if (before != self->power_saving())
                                   self->power_changed();
                           },
                           this),
                       g_object_unref);
    g_task_set_task_data(task.get(), g_strdup(media_status_.c_str()), g_free);
    g_task_run_in_thread(
        task.get(), +[](GTask *task, gpointer, gpointer data, GCancellable *) {
            try {
                companion::Connection peer(static_cast<const char *>(data), "status");
                g_task_return_int(task, peer.power);
            } catch (const std::exception &) {
                g_task_return_int(task, -1);
            }
        });
}
bool power_saving() const
{
    return android_power_.value_or(g_power_profile_monitor_get_power_saver_enabled(energy_.get()));
}
void setup_media(const Config &config)
{
    pipewire_ = config.pipewire;
    camera_ = config.camera;
    media_status_ = config.status;
    if (!media_status_.empty()) {
        update_power();
        power_poll_ = g_timeout_add_seconds(
            15,
            +[](gpointer p) -> gboolean {
                static_cast<Portal *>(p)->update_power();
                return G_SOURCE_CONTINUE;
            },
            this);
    }
    if (!camera_.empty())
        registrations_.push_back(register_interface(desktop, camera));
    if (config.cast) {
        int opcode, event, error;
        if (display_ && XQueryExtension(display_, "Composite", &opcode, &event, &error))
            sources_ |= 2;
        registrations_.push_back(register_interface(desktop, cast));
    }
    if (config.remote) {
        if (xtest_.available(display_))
            devices_ = 3;
        registrations_.push_back(register_interface(desktop, remote));
        registrations_.push_back(register_interface(desktop, clipboard));
        clip_ = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
        g_signal_connect(clip_, "owner-change",
                         G_CALLBACK(+[](GtkClipboard *, GdkEventOwnerChange *, gpointer data) {
                             auto *self = static_cast<Portal *>(data);
                             self->offer_changed();
                         }),
                         this);
    }
}
void end_stream(const std::string &key)
{
    auto it = streams_.find(key);
    if (it == streams_.end())
        return;
    auto stream = it->second;
    streams_.erase(it);
    if (!stream->request.empty()) {
        auto req = stream->request;
        stream->request.clear();
        close_request(req);
    }
    if (clipboard_session_ == key) {
        clipboard_session_.clear();
        clear_clipboard();
    }
    if (input_session_ == key) {
        for (auto keycode : stream->keys)
            xtest_.FakeKeyEvent(display_, keycode, false, CurrentTime);
        for (auto button : stream->buttons)
            xtest_.FakeButtonEvent(display_, button, false, CurrentTime);
        if (display_)
            XFlush(display_);
        input_session_.clear();
    }
}
void stop_stream(const Stream &s)
{
    if (!streams_.count(s->key))
        return;
    if (!s->request.empty()) {
        auto req = std::move(s->request);
        s->request.clear();
        finish(req, 2);
    }
    if (s->camera)
        end_stream(s->key);
    else {
        emit(s->owner.c_str(), s->key.c_str(), session, "Closed", g_variant_new("(a{sv})", nullptr));
        close_session(s->key);
    }
}
static void return_fd(GDBusMethodInvocation *call, int fd)
{
    Object<GUnixFDList> list(g_unix_fd_list_new(), g_object_unref);
    int index = g_unix_fd_list_append(list.get(), fd, nullptr);
    desk::check(index >= 0, "Unable to pass file descriptor");
    g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", index), list.get());
}
struct MediaCommand {
    desk::Args args;
    std::vector<char *> words;
    char **env;
    MediaCommand(const fs::path &dir, const fs::path &libs, desk::Args command) : args(std::move(command))
    {
        for (auto &arg : args)
            words.push_back(arg.data());
        words.push_back(nullptr);
        env = g_get_environ();
        if (!dir.empty())
            env = g_environ_setenv(env, "PIPEWIRE_RUNTIME_DIR", dir.c_str(), true);
        env = g_environ_setenv(env, "LD_LIBRARY_PATH", libs.c_str(), true);
    }
    MediaCommand(const MediaCommand &) = delete;
    MediaCommand &operator=(const MediaCommand &) = delete;
    ~MediaCommand() { g_strfreev(env); }

    char *output()
    {
        char *raw = nullptr;
        int status = -1;
        auto ok = g_spawn_sync(nullptr, words.data(), env, G_SPAWN_STDERR_TO_DEV_NULL, nullptr, nullptr, &raw,
                               nullptr, &status, nullptr);
        if (!ok || status != 0)
            g_clear_pointer(&raw, g_free);
        return raw;
    }
};
void start_helper(const Stream &s, desk::Args args)
{
    MediaCommand cmd(s->dir, pipewire_ / "lib", std::move(args));
    auto helper = std::make_unique<MediaHelper>();
    GError *error = nullptr;
    if (!g_spawn_async(nullptr, cmd.words.data(), cmd.env, G_SPAWN_DO_NOT_REAP_CHILD, nullptr, nullptr,
                       &helper->pid, &error))
        desk::success(error);
    s->processes.push_back(std::move(helper));
}
void announce(const Stream &s)
{
    s->started = true;
    auto req = s->request;
    s->request.clear();
    if (s->camera) {
        finish(req, 0);
        return;
    }
    GVariantBuilder reply;
    g_variant_builder_init(&reply, G_VARIANT_TYPE_VARDICT);
    if (s->remote) {
        if (!input_session_.empty())
            s->devices = 0;
        if (!clipboard_session_.empty())
            s->clipboard = false;
        if (s->devices)
            input_session_ = s->key;
        if (s->clipboard)
            clipboard_session_ = s->key;
        g_variant_builder_add(&reply, "{sv}", "devices", g_variant_new_uint32(s->devices));
        g_variant_builder_add(&reply, "{sv}", "clipboard_enabled", g_variant_new_boolean(s->clipboard));
    }
    if (s->node) {
        GVariantBuilder streams, fields;
        g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
        g_variant_builder_init(&fields, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&fields, "{sv}", "source_type", g_variant_new_uint32(s->source.window ? 2 : 1));
        g_variant_builder_add(&fields, "{sv}", "size", g_variant_new("(ii)", s->source.w, s->source.h));
        if (!s->source.window)
            g_variant_builder_add(&fields, "{sv}", "position", g_variant_new("(ii)", 0, 0));
        g_variant_builder_add(&streams, "(ua{sv})", s->node, &fields);
        g_variant_builder_add(&reply, "{sv}", "streams", g_variant_builder_end(&streams));
    }
    finish(req, 0, g_variant_builder_end(&reply));
    if (s->clipboard)
        offer_changed();
}
// Short queries run off the GTK thread and wait for their own child.
void query_graph(const Stream &s, desk::Args args, bool dump)
{
    auto *cb = dump ? new StreamCallback{this, s} : nullptr;
    Object<GTask> task(g_task_new(
                           nullptr, nullptr,
                           +[](GObject *, GAsyncResult *result, gpointer data) {
                               std::unique_ptr<StreamCallback> cb(static_cast<StreamCallback *>(data));
                               CString output(
                                   static_cast<char *>(g_task_propagate_pointer(G_TASK(result), nullptr)), g_free);
                               if (!cb)
                                   return;
                               auto s = cb->stream.lock();
                               if (!s)
                                   return;
                               s->query = false;
                               if (output && *output)
                                   try {
                                       cb->self->graph(s, output.get());
                                   } catch (const std::exception &e) {
                                       if (s->started)
                                           g_printerr("PipeWire graph: %s\n", e.what());
                                   }
                           },
                           cb),
                       g_object_unref);
    args.insert(args.begin(), {"/usr/bin/timeout", "2"});
    auto *cmd = new MediaCommand(s->dir, pipewire_ / "lib", std::move(args));
    g_task_set_task_data(
        task.get(), cmd, +[](gpointer data) { delete static_cast<MediaCommand *>(data); });
    if (dump)
        s->query = true;
    g_task_run_in_thread(
        task.get(), +[](GTask *task, gpointer, gpointer data, GCancellable *) {
            g_task_return_pointer(task, static_cast<MediaCommand *>(data)->output(), g_free);
        });
}
void graph(const Stream &s, std::string dump)
{
    // Strip optional parameter tables from older pw-dump releases.
    for (size_t start = 0; (start = dump.find("\n      \"params\": {\n", start)) != std::string::npos;) {
        auto end = dump.find("\n      }", start + 1);
        if (end == std::string::npos)
            break;
        dump.replace(start, end + 8 - start, "\n      \"params\": {}");
        ++start;
    }
    auto data = desk::parse(dump);
    if (!json_object_is_type(data.get(), json_type_array))
        return;
    auto value = [](json_object *obj, const char *name) {
        auto *v = obj ? json_object_object_get(obj, name) : nullptr;
        auto *str = v ? json_object_get_string(v) : nullptr;
        return std::string(str ? str : "");
    };
    std::map<std::string, json_object *> props, ports;
    std::set<std::string> linked;
    for (gsize i = 0; i < json_object_array_length(data.get()); ++i) {
        auto *entry = json_object_array_get_idx(data.get(), i);
        auto *info = json_object_object_get(entry, "info");
        if (!info)
            continue;
        auto *p = json_object_object_get(info, "props");
        auto id = value(entry, "id"), type = value(entry, "type");
        props[id] = p;
        if (type == "PipeWire:Interface:Node" && value(p, "node.name") == "fpc-x11-cast")
            s->node = json_object_get_int(json_object_object_get(entry, "id"));
        if (type == "PipeWire:Interface:Port")
            ports[id] = p;
        if (type == "PipeWire:Interface:Link")
            linked.insert(value(info, "input-port-id"));
    }
    if (!s->node)
        return;
    if (!s->started)
        announce(s);
    if (!s->linked)
        return;
    auto node = std::to_string(s->node);
    std::string output;
    for (auto &[id, p] : ports)
        if (value(p, "port.direction") == "out" && value(p, "node.id") == node)
            output = id;
    if (output.empty())
        return;
    for (auto &[id, p] : ports) {
        if (value(p, "port.direction") != "in" || linked.count(id))
            continue;
        auto *receiver = props[value(p, "node.id")];
        if (value(receiver, "media.class") != "Stream/Input/Video")
            continue;
        auto target = value(receiver, "target.object");
        if (target.empty())
            target = value(receiver, "node.target");
        if (target.empty() || target == "-1" || target == node || target == value(props[node], "object.serial") ||
            target == "fpc-x11-cast")
            query_graph(s, {pipewire_ / "bin/pw-link", output, id}, false);
    }
}
void inspect_graph(const Stream &s)
{
    for (auto &helper : s->processes)
        if (!helper->running())
            throw std::runtime_error("Capture helper exited");
    if (!s->started && g_get_monotonic_time() > s->deadline)
        throw std::runtime_error("No PipeWire source");
    if (s->query || (s->started && !s->linked) || !fs::exists(s->dir / "pipewire-0"))
        return;
    if (s->processes.size() == 1) {
        if (s->camera)
            start_helper(s, {docs_.work / "broker/flatpak-compat-media", "media", camera_, "camera", s->dir});
        else {
            desk::Args launch = {pipewire_ / "bin/fpc-x11-stream"};
            if (s->cursor == 2)
                launch.emplace_back("--cursor");
            if (s->source.window)
                launch.insert(launch.end(), {"--window", std::to_string(s->source.window),
                                             std::to_string(s->source.w) + "x" + std::to_string(s->source.h)});
            start_helper(s, launch);
        }
    }
    if (s->camera && s->processes.size() == 2) {
        if (!fs::exists(s->dir / "frame.bgrx"))
            return;
        std::string dimensions;
        std::ifstream(s->dir / "frame.size") >> dimensions;
        start_helper(s, {pipewire_ / "bin/fpc-x11-stream", "--frame-file", s->dir / "frame.bgrx", dimensions});
    }
    query_graph(s, {pipewire_ / "bin/pw-dump"}, true);
}
void start_graph(const Stream &s)
{
    std::string pattern = docs_.work / "run/cast-XXXXXX";
    desk::check(g_mkdtemp(pattern.data()), "Cannot create private stream directory");
    s->dir = pattern;
    desk::save(s->dir / "cast.conf", R"pw(
context.properties = { core.daemon = true core.name = pipewire-0 support.dbus = false }
context.spa-libs = { support.* = support/libspa-support videoconvert.* = videoconvert/libspa-videoconvert }
context.modules = [
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-metadata }
    { name = libpipewire-module-spa-node-factory }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-adapter }
    { name = libpipewire-module-link-factory }
    { name = libpipewire-module-access
      args = { access.socket = { pipewire-0 = unrestricted pipewire-0-manager = unrestricted } } }
]
context.objects = [
    { factory = spa-node-factory args = { factory.name = support.node.driver node.name = Dummy-Driver
        node.group = pipewire.dummy priority.driver = 20000 } }
]
)pw");
    start_helper(s, {pipewire_ / "bin/pipewire", "-c", s->dir / "cast.conf"});
    s->deadline = g_get_monotonic_time() + 15000000;
    s->timer = g_timeout_add_full(
        G_PRIORITY_DEFAULT, 300,
        +[](gpointer data) -> gboolean {
            auto *cb = static_cast<StreamCallback *>(data);
            auto s = cb->stream.lock();
            if (!s)
                return G_SOURCE_REMOVE;
            try {
                cb->self->inspect_graph(s);
            } catch (const std::exception &e) {
                g_printerr("PipeWire: %s\n", e.what());
                s->timer = 0;
                cb->self->stop_stream(s);
                return G_SOURCE_REMOVE;
            }
            return G_SOURCE_CONTINUE;
        },
        new StreamCallback{this, s}, +[](gpointer p) { delete static_cast<StreamCallback *>(p); });
}
void pipewire_remote(const Stream &s, GDBusMethodInvocation *call)
{
    if (!s->node || !s->started) {
        fail(call, "NotAllowed", "Share the source first");
        return;
    }
    auto path = (s->dir / "pipewire-0").string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    desk::check(path.size() < sizeof(address.sun_path), "PipeWire socket path too long");
    memcpy(address.sun_path, path.c_str(), path.size() + 1);
    desk::Fd fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    desk::check(connect(fd.n, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0,
                "PipeWire unavailable");
    s->linked = true;
    return_fd(call, fd.n);
}

void consent(const Stream &s, const char *parent, const std::string &app = {})
{
    std::vector<Source> sources;
    if (s->types & 1) {
        auto *root = gdk_get_default_root_window();
        sources.push_back({"Entire Linux desktop", gdk_window_get_width(root), gdk_window_get_height(root)});
    }
    if (s->types & 2) {
        MediaCommand windows(s->dir, pipewire_ / "lib",
                             {"/usr/bin/timeout", "2", pipewire_ / "bin/fpc-x11-stream", "--list-windows"});
        std::istringstream lines(desk::take(windows.output()));
        std::string line;
        while (std::getline(lines, line)) {
            std::istringstream input(line);
            Source src;
            if (!(input >> src.window >> src.w >> src.h) || !src.window || src.w < 1 || src.h < 1)
                continue;
            std::getline(input >> std::ws, src.label);
            if (src.label.empty())
                src.label = "Window " + std::to_string(src.window);
            sources.push_back(src);
        }
    }
    auto &r = requests_.at(s->request);
    const char *title = s->camera      ? "Share Android camera"
                        : s->types & 2 ? "Choose a Linux screen source"
                        : s->types     ? "Share Linux X11 display"
                                       : "Share Linux desktop";
    r.dialog =
        gtk_dialog_new_with_buttons(title, nullptr, GTK_DIALOG_MODAL, "_Cancel", GTK_RESPONSE_CANCEL, nullptr);
    auto *share = gtk_dialog_add_button(GTK_DIALOG(r.dialog), "_Share", GTK_RESPONSE_ACCEPT);
    auto *area = gtk_dialog_get_content_area(GTK_DIALOG(r.dialog));
    gtk_container_set_border_width(GTK_CONTAINER(area), 12);
    gtk_box_set_spacing(GTK_BOX(area), 8);
    auto label = [area](const std::string &msg) {
        auto *w = gtk_label_new(msg.c_str());
        gtk_label_set_line_wrap(GTK_LABEL(w), true);
        gtk_label_set_max_width_chars(GTK_LABEL(w), 56);
        gtk_container_add(GTK_CONTAINER(area), w);
    };
    GtkWidget *combo = nullptr;
    if (s->camera)
        label("Allow " + app + " to use the paired Android camera for this session?");
    if (s->types & 2) {
        label(sources.empty() ? "No Linux windows available" : "Choose a source to share");
        combo = gtk_combo_box_text_new();
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), "Select a source…");
        for (auto &src : sources)
            gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), src.label.c_str());
        gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
        gtk_container_add(GTK_CONTAINER(area), combo);
        gtk_widget_set_sensitive(share, false);
        g_signal_connect(combo, "changed", G_CALLBACK(+[](GtkComboBox *w, gpointer button) {
                             gtk_widget_set_sensitive(GTK_WIDGET(button), gtk_combo_box_get_active(w) > 0);
                         }),
                         share);
    } else if (s->types)
        label("Allow this application to stream the entire Linux desktop?");
    if (s->clipboard)
        label("Allow reading and writing the Linux clipboard during this session?");
    if (s->devices & 1)
        label("Allow keyboard control on this Linux desktop?");
    if (s->devices & 2)
        label("Allow pointer control on this Linux desktop?");
    r.stream = s->key;
    r.action = [this, weak = std::weak_ptr<Capture>(s), sources, combo](std::string path, int response) {
        auto s = weak.lock();
        if (!s)
            return;
        if (response != GTK_RESPONSE_ACCEPT) {
            if (!s->camera)
                s->request.clear();
            finish(path, 1);
            return;
        }
        if (!s->types && !s->camera) {
            announce(s);
            return;
        }
        if (!s->camera) {
            size_t index = combo ? gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) - 1 : 0;
            desk::check(index < sources.size(), "Missing source");
            s->source = sources[index];
        }
        auto &r = requests_.at(path);
        auto *dialog = r.dialog;
        r.dialog = nullptr;
        r.action = {};
        g_signal_handlers_disconnect_by_data(dialog, this);
        gtk_widget_destroy(dialog);
        start_graph(s);
    };
    present(s->request, parent);
    if (combo)
        gtk_widget_grab_focus(combo);
}
void media_call(const char *sender, std::string_view iface, std::string_view method, GVariant *params,
                GDBusMethodInvocation *call)
{
    Variant opts(g_variant_get_child_value(params, g_variant_n_children(params) - 1), g_variant_unref);
    if (iface == camera) {
        auto app = desk::application(desk::identity(bus_, identities_, sender));
        if (app.empty()) {
            fail(call, "NotAllowed", "Registered Flatpak required");
            return;
        }
        auto it = std::find_if(streams_.begin(), streams_.end(), [](auto &pair) { return pair.second->camera; });
        if (method == "OpenPipeWireRemote") {
            if (it == streams_.end() || it->second->owner != sender) {
                fail(call, "NotAllowed", "Camera consent required");
                return;
            }
            pipewire_remote(it->second, call);
            return;
        }
        auto req = create_request(sender, opts.get(), call);
        if (req.empty())
            return;
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
        if (it != streams_.end()) {
            finish(req, it->second->owner == sender && it->second->started ? 0 : 2);
            return;
        }
        auto s = std::make_shared<Capture>();
        s->owner = sender;
        s->key = "camera-" + desk::take(g_uuid_string_random());
        s->camera = true;
        s->request = req;
        streams_[s->key] = s;
        consent(s, "", app);
        return;
    }
    if (method == "CreateSession") {
        auto key = handle("session", sender, token(opts.get(), "session_handle_token"));
        if (sessions_.count(key)) {
            fail(call, "Exists", "Session token in use");
            return;
        }
        auto req = create_request(sender, opts.get(), call);
        if (req.empty())
            return;
        sessions_.emplace(key, Session{sender, register_interface(key, session)});
        auto s = std::make_shared<Capture>();
        s->key = key;
        s->owner = sender;
        s->remote = iface == remote;
        streams_[key] = s;
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "session_handle", g_variant_new_string(key.c_str()));
        finish(req, 0, g_variant_builder_end(&b));
        return;
    }
    const char *key;
    g_variant_get_child(params, 0, "&o", &key);
    auto it = streams_.find(key);
    if (it == streams_.end() || it->second->owner != sender || (!it->second->remote && iface != cast)) {
        fail(call, "NotAllowed", "Invalid desktop session");
        return;
    }
    auto s = it->second;
    if (method == "OpenPipeWireRemote") {
        pipewire_remote(s, call);
        return;
    }
    if (iface == clipboard) {
        clipboard_call(s, method, params, call);
        return;
    }
    if (method.substr(0, 6) == "Notify") {
        input(s, method, params, call);
        return;
    }
    if (!s->request.empty() || s->started) {
        fail(call, "NotAllowed", "Already started");
        return;
    }
    if (method == "SelectDevices" || method == "SelectSources") {
        bool devices = method == "SelectDevices";
        guint types = devices ? devices_ : 1, cursor = 1;
        g_variant_lookup(opts.get(), "types", "u", &types);
        g_variant_lookup(opts.get(), "cursor_mode", "u", &cursor);
        if (devices ? (s->selected || (types & ~devices_))
                    : (s->types || !(types & sources_) || cursor < 1 || cursor > 2))
            throw std::invalid_argument("Invalid selection");
        auto req = create_request(sender, opts.get(), call);
        if (req.empty())
            return;
        if (devices) {
            s->devices = types;
            s->selected = true;
        } else {
            s->types = types & sources_;
            s->cursor = cursor;
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", req.c_str()));
        finish(req, 0);
        return;
    }
    if (s->remote != (iface == remote) || (!s->clipboard && !s->devices && !s->types))
        throw std::invalid_argument("Select a source first");
    if ((s->clipboard && !clipboard_session_.empty()) || (s->devices && !input_session_.empty())) {
        fail(call, "NotAllowed", "Another remote session is active");
        return;
    }
    const char *parent;
    g_variant_get_child(params, 1, "&s", &parent);
    s->request = create_request(sender, opts.get(), call);
    if (s->request.empty())
        return;
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", s->request.c_str()));
    try {
        consent(s, parent);
    } catch (const std::exception &e) {
        g_printerr("Capture: %s\n", e.what());
        stop_stream(s);
    }
}
void input(const Stream &s, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    bool keyboard = method.find("NotifyKeyboard") == 0;
    if (input_session_ != s->key || !(s->devices & (keyboard ? 1 : 2)) || !s->started) {
        fail(call, "NotAllowed", "No permission for device");
        return;
    }
    auto require = [](bool ok) {
        if (!ok)
            throw std::invalid_argument("Invalid input event");
    };
    if (keyboard || method == "NotifyPointerButton") {
        int value;
        guint state;
        g_variant_get_child(params, 2, "i", &value);
        g_variant_get_child(params, 3, "u", &state);
        require(state <= 1 && value >= 0);
        unsigned code;
        if (keyboard) {
            code = method == "NotifyKeyboardKeysym" ? XKeysymToKeycode(display_, value) : unsigned(value) + 8;
            int min, max;
            XDisplayKeycodes(display_, &min, &max);
            require(code >= unsigned(min) && code <= unsigned(max));
        } else {
            static const unsigned buttons[] = {1, 3, 2, 8, 9, 10, 11, 12};
            require(value >= 272 && value <= 279);
            code = buttons[value - 272];
        }
        auto &held = keyboard ? s->keys : s->buttons;
        if (state || held.erase(code)) {
            if (state)
                held.insert(code);
            if (keyboard)
                xtest_.FakeKeyEvent(display_, code, state, CurrentTime);
            else
                xtest_.FakeButtonEvent(display_, code, state, CurrentTime);
        }
    } else if (method.find("NotifyPointerMotion") == 0) {
        double x, y;
        auto root = DefaultRootWindow(display_);
        Window ignored;
        int rx, ry, wx, wy;
        unsigned mask;
        if (method == "NotifyPointerMotionAbsolute") {
            guint node;
            g_variant_get_child(params, 2, "u", &node);
            g_variant_get_child(params, 3, "d", &x);
            g_variant_get_child(params, 4, "d", &y);
            require(node && s->node == node && x >= 0 && y >= 0 && x < s->source.w && y < s->source.h);
            if (s->source.window) {
                auto *d = gdk_display_get_default();
                gdk_x11_display_error_trap_push(d);
                XWindowAttributes a{};
                bool ok = XGetWindowAttributes(display_, s->source.window, &a) &&
                          XTranslateCoordinates(display_, s->source.window, root, 0, 0, &rx, &ry, &ignored);
                require(!gdk_x11_display_error_trap_pop(d) && ok);
                x = rx + x * a.width / s->source.w;
                y = ry + y * a.height / s->source.h;
            }
        } else {
            g_variant_get_child(params, 2, "d", &x);
            g_variant_get_child(params, 3, "d", &y);
            require(XQueryPointer(display_, root, &ignored, &ignored, &rx, &ry, &wx, &wy, &mask));
            x += rx;
            y += ry;
        }
        require(std::isfinite(x) && std::isfinite(y));
        auto *screen = DefaultScreenOfDisplay(display_);
        xtest_.FakeMotionEvent(display_, DefaultScreen(display_),
                               std::round(std::clamp(x, 0., double(screen->width - 1))),
                               std::round(std::clamp(y, 0., double(screen->height - 1))), CurrentTime);
    } else {
        auto scroll = [&](unsigned axis, int steps) {
            require(axis < 2 && steps >= -32 && steps <= 32);
            auto button = 4 + axis * 2 + unsigned(steps > 0);
            for (int i = 0; i < std::abs(steps); ++i) {
                xtest_.FakeButtonEvent(display_, button, true, CurrentTime);
                xtest_.FakeButtonEvent(display_, button, false, CurrentTime);
            }
        };
        if (method == "NotifyPointerAxisDiscrete") {
            guint axis;
            int steps;
            g_variant_get_child(params, 2, "u", &axis);
            g_variant_get_child(params, 3, "i", &steps);
            scroll(axis, steps);
        } else
            for (int i = 0; i < 2; ++i) {
                double delta;
                g_variant_get_child(params, 3 - i, "d", &delta);
                require(std::isfinite(delta));
                s->scroll[i] += std::clamp(delta, -480., 480.);
                int steps = int(s->scroll[i] / 15);
                s->scroll[i] -= steps * 15;
                scroll(i, steps);
            }
    }
    XFlush(display_);
    g_dbus_method_invocation_return_value(call, nullptr);
}
// GTK owns the X11 selection and handles incremental X11 transfers.
GtkClipboard *clip_ = nullptr;
static constexpr const char *plain = "text/plain", *utf8 = "text/plain;charset=utf-8", *png = "image/png";
static constexpr size_t max_clipboard = 8 * 1024 * 1024;
bool owns_ = false;
guint serial_ = 0;
uint64_t generation_ = 0;
std::map<std::string, std::string> targets_;
struct Paste {
    std::unique_ptr<desk::Fd> data;
    bool done = false, success = false;
};
std::map<guint, std::shared_ptr<Paste>> pastes_;
void reset_transfers()
{
    for (auto &[id, p] : pastes_) {
        p->success = false;
        p->done = true;
    }
    pastes_.clear();
    targets_.clear();
    ++generation_;
}
void clear_clipboard()
{
    if (owns_) {
        owns_ = false;
        gtk_clipboard_clear(clip_);
    }
    reset_transfers();
}
void offer(const desk::Args &types, bool own)
{
    auto it = streams_.find(clipboard_session_);
    if (it == streams_.end())
        return;
    GVariantBuilder opts, mimes;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_init(&mimes, G_VARIANT_TYPE_STRING_ARRAY);
    for (auto &type : types)
        g_variant_builder_add(&mimes, "s", type.c_str());
    g_variant_builder_add(&opts, "{sv}", "mime_types", g_variant_builder_end(&mimes));
    g_variant_builder_add(&opts, "{sv}", "session_is_owner", g_variant_new_boolean(own));
    emit(it->second->owner.c_str(), desktop, clipboard, "SelectionOwnerChanged",
         g_variant_new("(oa{sv})", clipboard_session_.c_str(), &opts));
}
void offer_changed()
{
    if (clipboard_session_.empty() || owns_)
        return;
    struct Update {
        Portal *self;
        uint64_t generation;
    };
    auto generation = ++generation_;
    gtk_clipboard_request_targets(
        clip_,
        +[](GtkClipboard *, GdkAtom *atoms, gint n, gpointer data) {
            std::unique_ptr<Update> cb(static_cast<Update *>(data));
            auto &self = *cb->self;
            if (cb->generation != self.generation_ || self.owns_)
                return;
            desk::Args types;
            if (n > 0 && gtk_targets_include_text(atoms, n)) {
                types.push_back(utf8);
                types.push_back(plain);
            }
            if (n > 0 && std::find(atoms, atoms + n, gdk_atom_intern_static_string(png)) != atoms + n)
                types.push_back(png);
            self.offer(types, false);
        },
        new Update{this, generation});
}
void paste(GtkSelectionData *selection)
{
    auto it = streams_.find(clipboard_session_);
    if (it == streams_.end() || pastes_.size() >= 8)
        return;
    auto atom = gtk_selection_data_get_target(selection);
    auto target = desk::take(gdk_atom_name(atom));
    auto choice = targets_.find(target);
    if (choice == targets_.end())
        return;
    auto mime = choice->second;
    auto serial = ++serial_;
    auto pending = std::make_shared<Paste>();
    pastes_[serial] = pending;
    emit(it->second->owner.c_str(), desktop, clipboard, "SelectionTransfer",
         g_variant_new("(osu)", clipboard_session_.c_str(), mime.c_str(), serial));
    auto timer = g_timeout_add_seconds(
        12,
        +[](gpointer p) -> gboolean {
            static_cast<Paste *>(p)->done = true;
            return G_SOURCE_CONTINUE;
        },
        pending.get());
    // GTK requests a synchronous reply. Keep processing D-Bus writes, close and cancellation while waiting.
    while (!pending->done)
        g_main_context_iteration(nullptr, true);
    g_source_remove(timer);
    pastes_.erase(serial);
    if (!pending->success || !pending->data)
        return;
    struct stat st {
    };
    int fd = pending->data->n;
    if (fstat(fd, &st) || st.st_size < 0 || size_t(st.st_size) > max_clipboard)
        return;
    std::string data(st.st_size, 0);
    if (pread(fd, data.data(), data.size(), 0) != st.st_size)
        return;
    if (mime != png && !g_utf8_validate(data.c_str(), data.size(), nullptr))
        return;
    gtk_selection_data_set(selection, atom, 8, reinterpret_cast<const guchar *>(data.data()), data.size());
}
void clipboard_call(const Stream &s, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    if (method == "RequestClipboard") {
        if (s->started || !s->request.empty()) {
            fail(call, "NotAllowed", "Request before starting");
            return;
        }
        s->clipboard = true;
        g_dbus_method_invocation_return_value(call, nullptr);
        return;
    }
    if (clipboard_session_ != s->key || !s->started) {
        fail(call, "NotAllowed", "Clipboard not granted");
        return;
    }
    if (method == "SetSelection") {
        Variant opts(g_variant_get_child_value(params, 1), g_variant_unref);
        Variant mimes(g_variant_lookup_value(opts.get(), "mime_types", G_VARIANT_TYPE_STRING_ARRAY),
                      g_variant_unref);
        if (!mimes)
            throw std::invalid_argument("Missing mime_types");
        desk::Args formats;
        for (gsize i = 0; i < g_variant_n_children(mimes.get()); ++i) {
            const char *value;
            g_variant_get_child(mimes.get(), i, "&s", &value);
            std::string type = value;
            if (type == plain || type == utf8 || type == png)
                formats.push_back(type);
        }
        if (formats.empty() && g_variant_n_children(mimes.get()))
            throw std::invalid_argument("Expected UTF-8 text or PNG");
        clear_clipboard();
        if (!formats.empty()) {
            for (auto &mime : formats) {
                targets_[mime] = mime;
                if (mime != png)
                    for (auto name : {"UTF8_STRING", utf8, plain})
                        targets_.emplace(name, mime);
            }
            std::vector<GtkTargetEntry> entries;
            for (auto &[key, value] : targets_)
                entries.push_back({const_cast<char *>(key.c_str()), 0, 0});
            owns_ = gtk_clipboard_set_with_data(
                clip_, entries.data(), entries.size(),
                +[](GtkClipboard *, GtkSelectionData *sel, guint, gpointer p) {
                    static_cast<Portal *>(p)->paste(sel);
                },
                +[](GtkClipboard *, gpointer p) {
                    auto *self = static_cast<Portal *>(p);
                    self->owns_ = false;
                    self->reset_transfers();
                },
                this);
            desk::check(owns_, "Cannot own clipboard");
        }
        g_dbus_method_invocation_return_value(call, nullptr);
        offer(formats, owns_);
        return;
    }
    if (method == "SelectionRead") {
        const char *type;
        g_variant_get_child(params, 1, "&s", &type);
        std::string mime = type;
        if (owns_ || (mime != plain && mime != utf8 && mime != png))
            throw std::invalid_argument("No such local selection");
        struct Read {
            Portal *self;
            Object<GDBusMethodInvocation> call;
            uint64_t generation;
        };
        auto complete = +[](Read *user, const guchar *data, gssize n) {
            std::unique_ptr<Read> job(user);
            try {
                desk::check(job->generation == job->self->generation_ && data && n >= 0 &&
                                size_t(n) <= max_clipboard,
                            "Clipboard data unavailable or changed");
                desk::Fd mem(memfd_create("linux-clipboard", MFD_CLOEXEC));
                desk::check(write(mem.n, data, n) == n && lseek(mem.n, 0, SEEK_SET) == 0, "Cannot copy selection");
                return_fd(job->call.get(), mem.n);
            } catch (const std::exception &e) {
                fail(job->call.get(), "Failed", e.what());
            }
        };
        struct Context {
            Read *job;
            decltype(complete) callback;
        };
        auto *ctx = new Context{
            new Read{this,
                     Object<GDBusMethodInvocation>(G_DBUS_METHOD_INVOCATION(g_object_ref(call)), g_object_unref),
                     generation_},
            complete};
        if (mime == png)
            gtk_clipboard_request_contents(
                clip_, gdk_atom_intern_static_string(png),
                +[](GtkClipboard *, GtkSelectionData *s, gpointer data) {
                    std::unique_ptr<Context> c(static_cast<Context *>(data));
                    c->callback(c->job, gtk_selection_data_get_data(s), gtk_selection_data_get_length(s));
                },
                ctx);
        else
            gtk_clipboard_request_text(
                clip_,
                +[](GtkClipboard *, const gchar *text, gpointer data) {
                    std::unique_ptr<Context> c(static_cast<Context *>(data));
                    c->callback(c->job, reinterpret_cast<const guchar *>(text), text ? strlen(text) : 0);
                },
                ctx);
        return;
    }
    guint id;
    g_variant_get_child(params, 1, "u", &id);
    auto it = pastes_.find(id);
    if (it == pastes_.end() || it->second->done)
        throw std::invalid_argument("Unknown clipboard transfer");
    auto &p = *it->second;
    if (method == "SelectionWrite") {
        if (p.data)
            throw std::invalid_argument("Duplicate write");
        p.data = std::make_unique<desk::Fd>(memfd_create("remote-clipboard", MFD_CLOEXEC));
        return_fd(call, p.data->n);
    } else {
        gboolean ok;
        g_variant_get_child(params, 2, "b", &ok);
        p.success = ok && p.data;
        p.done = true;
        g_dbus_method_invocation_return_value(call, nullptr);
    }
}
