// Optional USB portal. A bridge grants exactly one already-open device to a
// single application. Each D-Bus peer has a separate temporary ID and request.
static constexpr auto usb_interface = "org.freedesktop.portal.Usb";
struct UsbDevice {
    std::string app, vendor, product, cls, sub;
    char mode = 0;
    uint64_t dev = 0, ino = 0, rdev = 0;
};
struct UsbClient {
    std::string id = desk::take(g_uuid_string_random()), pending, ready;
    gint64 until = 0;
    std::unique_ptr<desk::Fd> lease;
};
UsbDevice usb_device_;
std::unique_ptr<desk::Fd> usb_link_;
std::map<std::string, UsbClient> usb_clients_;
std::set<std::string> usb_sessions_;
guint usb_watch_ = 0, usb_registration_ = 0;

static bool usb_hex(const std::string &s, size_t width)
{
    return s.size() == width && s.find_first_not_of("0123456789abcdef") == s.npos;
}
bool usb_match(std::string rule) const
{
    if (rule == "all")
        return true;
    validate_extra(!rule.empty() && rule.back() != '+', "Invalid USB filter");
    for (char &c : rule)
        c = g_ascii_tolower(c);
    std::set<std::string> seen;
    std::string term;
    std::istringstream input(rule);
    bool match = true;
    while (std::getline(input, term, '+')) {
        validate_extra(term.size() >= 5 && term[3] == ':' && seen.insert(term.substr(0, 3)).second,
                       "Invalid USB rule");
        auto value = term.substr(4);
        if (term.rfind("vnd:", 0) == 0 || term.rfind("dev:", 0) == 0) {
            validate_extra(usb_hex(value, 4), "Invalid USB ID");
            match &= value == (term[0] == 'v' ? usb_device_.vendor : usb_device_.product);
        } else {
            validate_extra(term.rfind("cls:", 0) == 0 && value.size() >= 4 && value[2] == ':' &&
                               usb_hex(value.substr(0, 2), 2) &&
                               (value.substr(3) == "*" || usb_hex(value.substr(3), 2)),
                           "Invalid USB class");
            match &= value.substr(0, 2) == usb_device_.cls &&
                     (value.substr(3) == "*" || value.substr(3) == usb_device_.sub);
        }
    }
    validate_extra(!seen.count("dev") || seen.count("vnd"), "USB device without vendor");
    return match;
}
bool usb_filter(GKeyFile *meta, const char *key) const
{
    if (!g_key_file_has_key(meta, "USB Devices", key, nullptr))
        return false;
    GError *error = nullptr;
    std::unique_ptr<char *, decltype(&g_strfreev)> rules(
        g_key_file_get_string_list(meta, "USB Devices", key, nullptr, &error), g_strfreev);
    desk::success(error);
    bool match = false;
    if (rules)
        for (auto **rule = rules.get(); *rule; ++rule)
            match |= usb_match(*rule); // Validate every rule, even after a match.
    return match;
}
bool usb_permitted(const char *sender)
{
    try {
        auto id = desk::identity(bus_, identities_, sender);
        auto &u = usb_device_;
        if (!usb_link_ || desk::application(id) != u.app)
            return false;
        auto meta = desk::keyfile(id.string() + ".flatpak-info");
        if (desk::take(g_key_file_get_string(meta.get(), "Application", "name", nullptr)) != u.app ||
            !usb_filter(meta.get(), "enumerable-devices") || usb_filter(meta.get(), "hidden-devices") ||
            desk::permission_value(bus_, "usb", "usb", u.app) != "yes")
            return false;
        // We do not read USB serial strings. A negative or ambiguous device
        // rule for the same VID:PID therefore denies the entire pair.
        constexpr auto store = "org.freedesktop.impl.portal.PermissionStore";
        Variant list(g_dbus_connection_call_sync(bus_, store, "/org/freedesktop/impl/portal/PermissionStore",
                                                 store, "List", g_variant_new("(s)", "usb"),
                                                 G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1200,
                                                 nullptr, nullptr),
                     g_variant_unref);
        if (!list)
            return false;
        auto prefix = "usb:" + u.vendor + "/" + u.product + "/";
        Variant keys(g_variant_get_child_value(list.get(), 0), g_variant_unref);
        GVariantIter it;
        g_variant_iter_init(&it, keys.get());
        const char *key;
        unsigned checks = 0;
        while (g_variant_iter_next(&it, "&s", &key))
            if (!g_ascii_strncasecmp(key, prefix.c_str(), prefix.size()) &&
                (++checks > 8 || desk::permission_value(bus_, "usb", key, u.app) != "yes"))
                return false;
        return true;
    } catch (const std::exception &) {
        return false;
    }
}
GVariant *usb_info() const
{
    GVariantBuilder fields, props;
    g_variant_builder_init(&fields, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&props, "{sv}", "ID_VENDOR_ID", g_variant_new_string(usb_device_.vendor.c_str()));
    g_variant_builder_add(&props, "{sv}", "ID_MODEL_ID", g_variant_new_string(usb_device_.product.c_str()));
    g_variant_builder_add(&fields, "{sv}", "properties", g_variant_builder_end(&props));
    g_variant_builder_add(&fields, "{sv}", "readable", g_variant_new_boolean(true));
    g_variant_builder_add(&fields, "{sv}", "writable", g_variant_new_boolean(usb_device_.mode == 'W'));
    return g_variant_builder_end(&fields);
}
void usb_event(const std::string &path, const std::string &owner, const char *action)
{
    GVariantBuilder events;
    g_variant_builder_init(&events, G_VARIANT_TYPE("a(ssa{sv})"));
    g_variant_builder_add(&events, "(ss@a{sv})", action, usb_clients_.at(owner).id.c_str(), usb_info());
    emit(owner.c_str(), desktop, usb_interface, "DeviceEvents",
         g_variant_new("(oa(ssa{sv}))", path.c_str(), &events));
}
void cancel_usb_request(const std::string &path)
{
    for (auto &[sender, client] : usb_clients_)
        if (client.pending == path)
            client.pending.clear();
}
void stop_usb()
{
    if (usb_watch_)
        g_source_remove(std::exchange(usb_watch_, 0));
    if (usb_registration_)
        g_dbus_connection_unregister_object(bus_, std::exchange(usb_registration_, 0));
    usb_link_.reset();
    while (!usb_sessions_.empty()) {
        auto path = *usb_sessions_.begin();
        auto &owner = sessions_.at(path).sender;
        if (usb_clients_.count(owner))
            usb_event(path, owner, "remove");
        emit(owner.c_str(), path.c_str(), session, "Closed", g_variant_new("(a{sv})", nullptr));
        close_session(path);
    }
    for (auto &[sender, client] : usb_clients_)
        if (!client.pending.empty())
            finish(client.pending, 2);
    usb_clients_.clear();
}
std::unique_ptr<desk::Fd> usb_acquire()
{
    auto &u = usb_device_;
    int socket = usb_link_->n;
    desk::check(send(socket, &u.mode, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1, "USB bridge not responding");
    char mode = 0;
    iovec data{&mode, 1};
    alignas(cmsghdr) unsigned char cbuf[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &data;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    auto n = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC);
    desk::check(n > 0, "USB device unavailable");
    std::vector<desk::Fd> incoming;
    for (auto *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(sizeof(int)))
            continue;
        auto count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof fd);
            incoming.emplace_back(fd);
        }
    }
    desk::check(n == 1 && mode == u.mode && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) && incoming.size() == 1,
                "Invalid USB bridge reply");
    int flags = fcntl(incoming[0].n, F_GETFL);
    struct stat st {
    };
    desk::check(flags >= 0 && !(flags & O_PATH) && (flags & O_ACCMODE) == (mode == 'W' ? O_RDWR : O_RDONLY) &&
                    !fstat(incoming[0].n, &st) && st.st_dev == u.dev && st.st_ino == u.ino && st.st_rdev == u.rdev,
                "USB descriptor or access mode changed");
    return std::make_unique<desk::Fd>(std::move(incoming[0]));
}
void usb_call(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    if (method == "ReleaseDevices") {
        auto it = usb_clients_.find(sender);
        Variant input(g_variant_get_child_value(params, 0), g_variant_unref);
        const char *id;
        if (it == usb_clients_.end() || !it->second.lease || g_variant_n_children(input.get()) != 1)
            return denied(call);
        g_variant_get_child(input.get(), 0, "&s", &id);
        if (it->second.id != id)
            return denied(call);
        it->second.lease.reset();
        g_dbus_method_invocation_return_value(call, nullptr);
        return;
    }
    if (!usb_permitted(sender))
        return fail(call, "NotAllowed", "USB app or device permission is missing");
    auto &client = usb_clients_[sender];
    if (method == "EnumerateDevices") {
        GVariantBuilder devices;
        g_variant_builder_init(&devices, G_VARIANT_TYPE("a(sa{sv})"));
        g_variant_builder_add(&devices, "(s@a{sv})", client.id.c_str(), usb_info());
        g_dbus_method_invocation_return_value(call, g_variant_new("(a(sa{sv}))", &devices));
    } else if (method == "CreateSession") {
        Variant options(g_variant_get_child_value(params, 0), g_variant_unref);
        auto path = handle("session", sender, token(options.get(), "session_handle_token"));
        if (sessions_.count(path))
            return fail(call, "Exists", "Session handle in use");
        sessions_.emplace(path, Session{sender, register_interface(path, session)});
        usb_sessions_.insert(path);
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        usb_event(path, sender, "add");
    } else if (method == "AcquireDevices") {
        if (!client.pending.empty() || client.lease ||
            (!client.ready.empty() && g_get_monotonic_time() < client.until))
            return fail(call, "Exists", "Finish or release the previous USB request first");
        Variant devices(g_variant_get_child_value(params, 1), g_variant_unref);
        Variant options(g_variant_get_child_value(params, 2), g_variant_unref);
        validate_extra(g_variant_n_children(devices.get()) == 1, "This bridge exposes exactly one USB device");
        const char *id, *parent;
        GVariant *raw;
        g_variant_get_child(params, 0, "&s", &parent);
        g_variant_get_child(devices.get(), 0, "(&s@a{sv})", &id, &raw);
        Variant access(raw, g_variant_unref);
        gboolean writable = false;
        validate_extra(!g_variant_n_children(raw) ||
                           (g_variant_n_children(raw) == 1 && g_variant_lookup(raw, "writable", "b", &writable)),
                       "Invalid USB access option");
        if (client.id != id || bool(writable) != (usb_device_.mode == 'W'))
            return fail(call, "NotAllowed", "Device or descriptor mode does not match");
        auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        client.ready.clear();
        client.pending = path;
        auto &request = requests_.at(path);
        auto &u = usb_device_;
        extra_dialog(request, "Allow USB device access",
                     u.app + " requests " + (writable ? "read/write" : "read-only") + " access to USB device " +
                         u.vendor + ":" + u.product + ". Disconnecting the device ends hardware access.",
                     "_Allow once");
        request.action = [this, owner = std::string(sender)](std::string key, int code) {
            if (code != GTK_RESPONSE_ACCEPT)
                return finish(key, 1);
            if (!usb_permitted(owner.c_str()))
                return finish(key, 2);
            auto &c = usb_clients_.at(owner);
            c.ready = key;
            c.until = g_get_monotonic_time() + 60000000;
            finish(key, 0);
        };
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        present(path, parent);
    } else {
        const char *key;
        g_variant_get_child(params, 0, "&o", &key);
        if (client.ready != key || g_get_monotonic_time() >= client.until)
            return denied(call);
        client.ready.clear();
        GVariantBuilder result, devices;
        g_variant_builder_init(&result, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_init(&devices, G_VARIANT_TYPE("a(sa{sv})"));
        Object<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        try {
            auto fd = usb_acquire();
            int index = g_unix_fd_list_append(fds.get(), fd->n, nullptr);
            desk::check(index >= 0, "Cannot pass USB descriptor");
            g_variant_builder_add(&result, "{sv}", "success", g_variant_new_boolean(true));
            g_variant_builder_add(&result, "{sv}", "fd", g_variant_new_handle(index));
            client.lease = std::move(fd);
        } catch (const std::exception &) {
            g_variant_builder_add(&result, "{sv}", "success", g_variant_new_boolean(false));
            g_variant_builder_add(&result, "{sv}", "error", g_variant_new_string("USB device unavailable"));
        }
        g_variant_builder_add(&devices, "(s@a{sv})", client.id.c_str(), g_variant_builder_end(&result));
        g_dbus_method_invocation_return_value_with_unix_fd_list(
            call, g_variant_new("(a(sa{sv})b)", &devices, true), fds.get());
        if (!client.lease)
            stop_usb();
    }
}
void setup_usb(const fs::path &path)
{
    if (path.empty() || identities_.empty() ||
        !(g_dbus_connection_get_capabilities(bus_) & G_DBUS_CAPABILITY_FLAGS_UNIX_FD_PASSING))
        return;
    try {
        struct stat st {
        };
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        usbhost::require(path.is_absolute() && path == path.lexically_normal() &&
                         path.string().size() < sizeof addr.sun_path && !lstat(path.c_str(), &st) &&
                         S_ISSOCK(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 0077));
        memcpy(addr.sun_path, path.c_str(), path.string().size() + 1);
        auto link = std::make_unique<desk::Fd>(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
        timeval timeout{1, 0};
        usbhost::require(!setsockopt(link->n, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) &&
                         !setsockopt(link->n, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) &&
                         !connect(link->n, reinterpret_cast<sockaddr *>(&addr), sizeof addr));
        ucred peer{};
        socklen_t size = sizeof peer;
        usbhost::require(!getsockopt(link->n, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof peer &&
                         peer.uid == getuid() && peer.pid > 1);
        char buf[512];
        auto n = recv(link->n, buf, sizeof buf, MSG_TRUNC);
        usbhost::require(n > 0 && n < ssize_t(sizeof buf));
        std::istringstream message(std::string(buf, size_t(n)));
        auto &u = usb_device_;
        std::string version, extra;
        usbhost::require((message >> version >> u.app >> u.vendor >> u.product >> u.cls >> u.sub >> u.mode >>
                          u.dev >> u.ino >> u.rdev) &&
                         !(message >> extra) && version == "FPC-USB-1" && usbhost::valid_app(u.app) &&
                         usb_hex(u.vendor, 4) && usb_hex(u.product, 4) && usb_hex(u.cls, 2) && usb_hex(u.sub, 2) &&
                         (u.mode == 'R' || u.mode == 'W'));
        static const char xml[] = R"xml(<node><interface name="org.freedesktop.portal.Usb">
        <property name="version" type="u" access="read"/>
        <method name="CreateSession"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
        <method name="EnumerateDevices"><arg type="a{sv}"/><arg type="a(sa{sv})" direction="out"/></method>
        <method name="AcquireDevices"><arg type="s"/><arg type="a(sa{sv})"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
        <method name="FinishAcquireDevices"><arg type="o"/><arg type="a{sv}"/><arg type="a(sa{sv})" direction="out"/><arg type="b" direction="out"/></method>
        <method name="ReleaseDevices"><arg type="as"/><arg type="a{sv}"/></method>
        <signal name="DeviceEvents"><arg type="o"/><arg type="a(ssa{sv})"/></signal>
        </interface></node>)xml";
        static const GDBusInterfaceVTable vtable{
            +[](GDBusConnection *, const char *sender, const char *, const char *, const char *method,
                GVariant *params, GDBusMethodInvocation *call, gpointer data) {
                try {
                    static_cast<Portal *>(data)->usb_call(sender, method, params, call);
                } catch (const std::invalid_argument &e) {
                    fail(call, "InvalidArgument", e.what());
                } catch (const std::exception &) {
                    fail(call, "Failed", "USB request failed");
                }
            },
            property,
            nullptr,
            {nullptr}};
        InterfaceInfo info(g_dbus_node_info_new_for_xml(xml, nullptr), g_dbus_node_info_unref);
        usbhost::require(bool(info));
        usb_registration_ =
            g_dbus_connection_register_object(bus_, desktop, info->interfaces[0], &vtable, this, nullptr, nullptr);
        usbhost::require(usb_registration_ != 0);
        usb_link_ = std::move(link);
        usb_watch_ = g_unix_fd_add(
            usb_link_->n, GIOCondition(G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL),
            +[](gint, GIOCondition, gpointer data) -> gboolean {
                auto *self = static_cast<Portal *>(data);
                self->usb_watch_ = 0;
                self->stop_usb();
                return G_SOURCE_REMOVE;
            },
            this);
    } catch (const std::exception &) {
        stop_usb();
        g_printerr("USB bridge unavailable\n");
    }
}
