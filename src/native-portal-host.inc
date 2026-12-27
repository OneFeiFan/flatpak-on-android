// Optional desktop services. The session launcher supplies only specific Linux
// Unix sockets, never a bus address obtained from a Flatpak caller.
static constexpr auto rt_portal = "org.freedesktop.portal.Realtime";
static constexpr auto game_portal = "org.freedesktop.portal.GameMode";
static constexpr auto geo_portal = "org.freedesktop.portal.Location";
static constexpr auto props_iface = "org.freedesktop.DBus.Properties";
static constexpr auto geo_client = "org.freedesktop.GeoClue2.Client";
static constexpr auto geo_fix = "org.freedesktop.GeoClue2.Location";
static bool is_host_portal(std::string_view iface)
{
    return iface == rt_portal || iface == game_portal || iface == geo_portal;
}

struct HostService {
    const char *portal, *name, *object, *iface;
    GDBusConnection *bus = nullptr;
    std::string owner{};
    guint registration = 0;
    std::vector<guint> subscriptions{};
    bool ready() const { return registration && bus && !g_dbus_connection_is_closed(bus); }
};
HostService rt_{rt_portal, "org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1",
                "org.freedesktop.RealtimeKit1"};
HostService game_{game_portal, "com.feralinteractive.GameMode", "/com/feralinteractive/GameMode",
                  "com.feralinteractive.GameMode"};
HostService geo_{geo_portal, "org.freedesktop.GeoClue2", "/org/freedesktop/GeoClue2/Manager",
                 "org.freedesktop.GeoClue2.Manager"};
Object<GDBusConnection> host_system_{nullptr, g_object_unref}, host_session_{nullptr, g_object_unref};
gint rt_max_ = 0, nice_min_ = 0;
gint64 rt_usec_ = 0;
gint game_count_ = 0;
guint geo_level_ = 0;
static constexpr std::array<guint, 6> geo_accuracy_{0, 1, 4, 5, 6, 8};

// A live socket does not guarantee a working D-Bus authentication exchange.
// Bound the handshake and the startup queries together. Normal method calls
// retain their individual timeouts after the probe is complete.
struct HostProbe {
    Object<GCancellable> cancel{g_cancellable_new(), g_object_unref};
    GPtr<GAsyncQueue, g_async_queue_unref> done{g_async_queue_new(), g_async_queue_unref};
    GThread *thread = nullptr;
    explicit HostProbe(bool requested)
    {
        if (!requested)
            return;
        thread = g_thread_try_new("fpc-host-probe", +[](gpointer ptr) -> gpointer {
            auto &p = *static_cast<HostProbe *>(ptr);
            if (!g_async_queue_timeout_pop(p.done.get(), 1250 * G_TIME_SPAN_MILLISECOND))
                g_cancellable_cancel(p.cancel.get());
            return nullptr;
        }, this, nullptr);
    }
    ~HostProbe()
    {
        if (thread) {
            g_async_queue_push(done.get(), this);
            g_thread_join(thread);
        }
    }
};
GCancellable *host_probe_ = nullptr;
Variant hcall(GDBusConnection *bus, const char *name, const char *path, const char *iface,
              const char *method, GVariant *args, const char *result, int timeout = 1500)
{
    return Variant(g_dbus_connection_call_sync(bus, name, path, iface, method, args, G_VARIANT_TYPE(result),
                                               G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, host_probe_, nullptr),
                   g_variant_unref);
}
Variant hcall(const HostService &service, const char *method, GVariant *args, const char *reply)
{
    return hcall(service.bus, service.owner.c_str(), service.object, service.iface, method, args, reply);
}
Variant host_data(const HostService &service, const char *path, const char *iface)
{
    auto value = hcall(service.bus, service.owner.c_str(), path, props_iface, "GetAll",
                       g_variant_new("(s)", iface), "(a{sv})");
    return Variant(value ? g_variant_get_child_value(value.get(), 0) : nullptr, g_variant_unref);
}
std::string host_name(GDBusConnection *bus, const char *name)
{
    auto r = hcall(bus, dbus, dbus_path, dbus, "GetNameOwner", g_variant_new("(s)", name), "(s)");
    if (!r)
        return {};
    const char *owner;
    g_variant_get(r.get(), "(&s)", &owner);
    return g_dbus_is_unique_name(owner) ? owner : "";
}
Object<GDBusConnection> connect_host(const std::string &path)
{
    Object<GDBusConnection> bus(nullptr, g_object_unref);
    struct stat st {
    };
    if (path.empty() || path.front() != '/' || stat(path.c_str(), &st) || !S_ISSOCK(st.st_mode))
        return bus;
    auto address = "unix:path=" + desk::take(g_dbus_address_escape_value(path.c_str()));
    bus.reset(g_dbus_connection_new_for_address_sync(
        address.c_str(),
        GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                             G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, host_probe_, nullptr));
    if (!bus)
        return bus;
    g_dbus_connection_set_exit_on_close(bus.get(), false);
    // The desktop and host daemon must address the same PIDs. Nested namespaces
    // with incompatible PID numbering must not receive requests.
    auto id = hcall(bus.get(), dbus, dbus_path, dbus, "GetConnectionUnixProcessID",
                    g_variant_new("(s)", g_dbus_connection_get_unique_name(bus.get())), "(u)");
    guint pid = 0;
    if (id)
        g_variant_get(id.get(), "(u)", &pid);
    if (pid != guint(getpid()) ||
        !g_strcmp0(g_dbus_connection_get_guid(bus_), g_dbus_connection_get_guid(bus.get()))) {
        bus.reset();
        return bus;
    }
    g_signal_connect(bus.get(), "closed",
                     G_CALLBACK((+[](GDBusConnection *connection, gboolean, GError *, gpointer data) {
                         auto *self = static_cast<Portal *>(data);
                         for (auto *s : {&self->rt_, &self->game_, &self->geo_})
                             if (s->bus == connection)
                                 self->drop_host(*s);
                     })),
                     this);
    return bus;
}

bool host_methods(const HostService &s)
{
    auto data = hcall(s.bus, s.owner.c_str(), s.object, "org.freedesktop.DBus.Introspectable", "Introspect",
                      nullptr, "(s)");
    if (!data)
        return false;
    const char *xml;
    g_variant_get(data.get(), "(&s)", &xml);
    InterfaceInfo node(g_dbus_node_info_new_for_xml(xml, nullptr), g_dbus_node_info_unref);
    auto *iface = node ? g_dbus_node_info_lookup_interface(node.get(), s.iface) : nullptr;
    auto types = [](GDBusArgInfo **args) {
        std::string str;
        for (; args && *args; ++args)
            str += (*args)->signature;
        return str;
    };
    auto matches = [&](const char *name, const char *in, const char *out) {
        auto *m = iface ? g_dbus_interface_info_lookup_method(iface, name) : nullptr;
        return m && types(m->in_args) == in && types(m->out_args) == out;
    };
    if (&s == &rt_)
        return matches("MakeThreadRealtimeWithPID", "ttu", "") &&
               matches("MakeThreadHighPriorityWithPID", "tti", "");
    if (&s == &geo_)
        return matches("CreateClient", "", "o") && matches("DeleteClient", "o", "");
    for (auto *method : {"RegisterGame", "UnregisterGame", "QueryStatus"})
        if (!matches(method, "i", "i") || !matches((std::string(method) + "ByPID").c_str(), "ii", "i"))
            return false;
    return true;
}
bool probe_host(HostService &s, GDBusConnection *bus)
{
    if (!bus || identities_.empty())
        return false;
    s.bus = bus;
    s.owner = host_name(bus, s.name);
    if (s.owner.empty() || !host_methods(s))
        return false;
    if (&s == &rt_) {
        // RealtimeKit implements Properties.Get, but not necessarily GetAll.
        auto limit = [&](const char *key, const char *type, auto &out) {
            auto result = hcall(s.bus, s.owner.c_str(), s.object, props_iface, "Get",
                                g_variant_new("(ss)", s.iface, key), "(v)");
            if (!result)
                return false;
            GVariant *boxed;
            g_variant_get(result.get(), "(v)", &boxed);
            Variant value(boxed, g_variant_unref);
            if (!g_variant_is_of_type(value.get(), G_VARIANT_TYPE(type)))
                return false;
            g_variant_get(value.get(), type, &out);
            return true;
        };
        if (!limit("MaxRealtimePriority", "i", rt_max_) || !limit("MinNiceLevel", "i", nice_min_) ||
            !limit("RTTimeUSecMax", "x", rt_usec_) || rt_max_ < 0 || rt_max_ > 99 || nice_min_ < -20 ||
            nice_min_ > 19 || rt_usec_ < -1)
            return false;
    } else {
        auto props = host_data(s, s.object, s.iface);
        if (!props)
            return false;
        if (&s == &game_) {
            if (!g_variant_lookup(props.get(), "ClientCount", "i", &game_count_) || game_count_ < 0)
                return false;
        } else if (!g_variant_lookup(props.get(), "AvailableAccuracyLevel", "u", &geo_level_) || !geo_level_)
            return false;
    }
    s.subscriptions.push_back(g_dbus_connection_signal_subscribe(
        bus, dbus, dbus, "NameOwnerChanged", dbus_path, s.name, G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *bus, const char *, const char *, const char *, const char *, GVariant *args,
            gpointer data) {
            auto *self = static_cast<Portal *>(data);
            const char *name, *old, *now;
            g_variant_get(args, "(&s&s&s)", &name, &old, &now);
            for (auto *service : {&self->rt_, &self->game_, &self->geo_})
                if (service->bus == bus && !strcmp(service->name, name) && service->owner == old &&
                    service->owner != now)
                    self->drop_host(*service);
        },
        this, nullptr));
    if (host_name(bus, s.name) != s.owner)
        return false;
    s.registration = register_interface(desktop, s.portal);
    return true;
}
void drop_host(HostService &s)
{
    for (auto id : s.subscriptions)
        g_dbus_connection_signal_unsubscribe(s.bus, id);
    s.subscriptions.clear();
    if (!s.registration)
        return;
    g_dbus_connection_unregister_object(bus_, s.registration);
    s.registration = 0;
    if (&s == &geo_) {
        while (!locations_.empty())
            revoke_location(locations_.begin()->first);
    }
    if (&s == &game_)
        release_games(nullptr);
    s.owner.clear();
}
void setup_hosts(const Config &config)
{
    HostProbe probe(!config.host_system_bus.empty() || !config.host_session_bus.empty());
    if (!probe.thread)
        return;
    host_probe_ = probe.cancel.get();
    host_system_ = connect_host(config.host_system_bus);
    host_session_ = connect_host(config.host_session_bus);
    for (auto *s : {&rt_, &game_, &geo_}) {
        bool session_bus = s == &game_;
        if ((session_bus ? config.host_session_bus : config.host_system_bus).empty())
            continue;
        if (!probe_host(*s, session_bus ? host_session_.get() : host_system_.get()))
            drop_host(*s);
        g_print("HostPortal %s %s\n", s->portal, s->ready() ? "ready" : "unavailable");
    }
    host_probe_ = nullptr;
    if (game_.ready())
        subscribe_games();
    if (geo_.ready())
        subscribe_location();
}
void stop_hosts()
{
    host_alive_.reset();
    if (game_poll_)
        g_source_remove(game_poll_);
    for (auto *bus : {host_session_.get(), host_system_.get()})
        if (bus)
            g_signal_handlers_disconnect_by_data(bus, this);
    for (auto *s : {&rt_, &game_, &geo_})
        drop_host(*s);
}
GVariant *host_property(std::string_view iface, std::string_view name) const
{
    if (name == "version")
        return g_variant_new_uint32(iface == game_portal ? 4 : 1);
    if (name == "MaxRealtimePriority")
        return g_variant_new_int32(rt_max_);
    if (name == "MinNiceLevel")
        return g_variant_new_int32(nice_min_);
    if (name == "RTTimeUSecMax")
        return g_variant_new_int64(rt_usec_);
    return g_variant_new_boolean(game_count_ > 0);
}

// The session bus sees xdg-dbus-proxy's PID. Match two independent broker
// records (proxy and live launch) by application, instance and /proc birth time.
struct HostTask {
    pid_t pid = 0, parent = 0;
    guint64 birth = 0;
    bool alive = false;
    std::string key() const { return std::to_string(pid) + "." + std::to_string(birth); }
};
static HostTask host_task(pid_t pid)
{
    if (pid <= 1)
        return {};
    auto proc = fs::path("/proc") / std::to_string(pid);
    struct stat st {
    };
    if (stat(proc.c_str(), &st) || st.st_uid != getuid())
        return {};
    std::string line;
    std::ifstream input(proc / "stat");
    std::getline(input, line);
    auto end = line.rfind(") ");
    if (end == std::string::npos)
        return {};
    std::istringstream fields(line.substr(end + 2));
    char state;
    HostTask task;
    if (!(fields >> state >> task.parent))
        return {};
    for (int i = 5; i < 22; i++)
        if (!(fields >> line))
            return {};
    if (!(fields >> task.birth) || !task.birth)
        return {};
    task.pid = pid;
    task.alive = state != 'Z' && state != 'X';
    return task;
}
static std::string host_instance(const fs::path &record, const std::string &app)
{
    if (!fs::is_regular_file(fs::symlink_status(record)) || desk::application(record) != app)
        return {};
    auto file = record.string() + ".flatpak-info";
    if (!fs::is_regular_file(fs::symlink_status(file)))
        return {};
    auto meta = desk::keyfile(file);
    if (desk::take(g_key_file_get_string(meta.get(), "Application", "name", nullptr)) != app)
        return {};
    auto instance = desk::take(g_key_file_get_string(meta.get(), "Instance", "instance-id", nullptr));
    if (instance.empty() || instance.size() > 20 || instance.find_first_not_of("0123456789") != std::string::npos)
        return {};
    return instance;
}
HostTask own_host_task(const std::string &app, const fs::path &identity, pid_t pid)
{
    auto instance = host_instance(identity, app);
    if (instance.empty())
        return {};
    auto first = host_task(pid), current = first;
    for (int i = 0; i < 64 && current.alive; i++) {
        auto record = identities_ / "applications" / current.key();
        if (fs::exists(record)) {
            if (host_instance(record, app) != instance)
                return {};
            auto now = host_task(pid);
            return now.alive && now.birth == first.birth ? now : HostTask{};
        }
        current = host_task(current.parent);
    }
    return {};
}
void schedule_thread(const fs::path &identity, const std::string &app, std::string_view method, GVariant *params,
                     GDBusMethodInvocation *call)
{
    guint64 pid, tid;
    g_variant_get_child(params, 0, "t", &pid);
    g_variant_get_child(params, 1, "t", &tid);
    if (pid <= 1 || pid > INT_MAX || tid <= 1 || tid > INT_MAX || !own_host_task(app, identity, pid).alive)
        return denied(call);
    auto task = fs::path("/proc") / std::to_string(pid) / "task" / std::to_string(tid);
    struct stat st {
    };
    if (stat(task.c_str(), &st) || st.st_uid != getuid())
        return denied(call);
    if (method == "MakeThreadRealtimeWithPID") {
        guint priority;
        g_variant_get_child(params, 2, "u", &priority);
        if (!priority || priority > guint(rt_max_))
            return fail(call, "NotAllowed", "Priority exceeds RealtimeKit limits");
    } else {
        gint priority;
        g_variant_get_child(params, 2, "i", &priority);
        if (priority < nice_min_ || priority > 19)
            return fail(call, "NotAllowed", "Nice value outside RealtimeKit limits");
    }
    if (!rt_.ready() || !hcall(rt_, std::string(method).c_str(), params, "()"))
        return fail(call, "Failed", "RealtimeKit rejected the request");
    g_dbus_method_invocation_return_value(call, nullptr);
}

struct Game {
    std::string owner;
    HostTask target, requester;
};
std::map<pid_t, Game> games_;
guint game_poll_ = 0;
void game_active(gint count)
{
    bool changed = (game_count_ > 0) != (count > 0);
    game_count_ = count;
    if (changed) {
        GVariantBuilder props;
        g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&props, "{sv}", "Active", g_variant_new_boolean(count > 0));
        emit(nullptr, desktop, props_iface, "PropertiesChanged",
             g_variant_new("(sa{sv}as)", game_portal, &props, nullptr));
    }
}
void subscribe_games()
{
    game_.subscriptions.push_back(g_dbus_connection_signal_subscribe(
        game_.bus, game_.owner.c_str(), props_iface, "PropertiesChanged", game_.object, game_.iface,
        G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *args,
            gpointer data) {
            if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(sa{sv}as)")))
                return;
            Variant props(g_variant_get_child_value(args, 1), g_variant_unref);
            gint count;
            if (g_variant_lookup(props.get(), "ClientCount", "i", &count) && count >= 0)
                static_cast<Portal *>(data)->game_active(count);
        },
        this, nullptr));
}
static pid_t game_pidfd(GDBusMethodInvocation *call, int index)
{
    desk::Fd fd(desk::Shared::extract(call, index));
    if (fs::read_symlink(desk::descriptor_path(fd.n)) != "anon_inode:[pidfd]")
        return 0;
    std::ifstream info("/proc/self/fdinfo/" + std::to_string(fd.n));
    std::string line;
    while (std::getline(info, line)) {
        std::istringstream fields(line);
        std::string key;
        pid_t pid;
        if ((fields >> key >> pid) && key == "Pid:")
            return pid;
    }
    return 0;
}
int game_method(std::string method, const Game &g)
{
    if (!game_.bus || g_dbus_connection_is_closed(game_.bus) || game_.owner.empty())
        return -1;
    GVariant *args;
    if (g.target.pid == g.requester.pid)
        args = g_variant_new("(i)", g.target.pid);
    else {
        // gamemoded's integer ByPID methods take requester before target.
        // The public portal takes the opposite order.
        method += "ByPID";
        args = g_variant_new("(ii)", g.requester.pid, g.target.pid);
    }
    auto r = hcall(game_, method.c_str(), args, "(i)");
    if (!r)
        return -1;
    gint code;
    g_variant_get(r.get(), "(i)", &code);
    return code;
}
void release_games(const char *sender, bool expired_only = false)
{
    for (auto it = games_.begin(); it != games_.end();) {
        auto &g = it->second;
        if (sender && g.owner != sender) {
            ++it;
            continue;
        }
        auto target = host_task(g.target.pid), who = host_task(g.requester.pid);
        bool same = target.birth == g.target.birth && who.birth == g.requester.birth;
        if (expired_only && same && target.alive && who.alive) {
            ++it;
            continue;
        }
        // Never unregister an unrelated task that reused a PID.
        if ((target.birth == g.target.birth ||
             (!target.pid && !fs::exists("/proc/" + std::to_string(g.target.pid)))) &&
            (who.birth == g.requester.birth ||
             (!who.pid && !fs::exists("/proc/" + std::to_string(g.requester.pid)))))
            game_method("UnregisterGame", g);
        it = games_.erase(it);
    }
}
void game_request(const char *sender, const fs::path &identity, const std::string &app, std::string_view method,
                  GVariant *params, GDBusMethodInvocation *call)
{
    const auto by = method.find("By");
    auto base = std::string(method.substr(0, by));
    gint target, requester;
    if (method.find("ByPIDFd") != method.npos) {
        g_variant_get(params, "(hh)", &target, &requester);
        target = game_pidfd(call, target);
        requester = game_pidfd(call, requester);
    } else if (by != method.npos)
        g_variant_get(params, "(ii)", &target, &requester);
    else {
        g_variant_get(params, "(i)", &target);
        requester = target;
    }
    Game g{sender, own_host_task(app, identity, target), own_host_task(app, identity, requester)};
    if (!g.target.alive || !g.requester.alive)
        return denied(call);
    auto found = games_.find(target);
    int result = -1;
    if (base == "QueryStatus")
        result = game_method(base, g);
    else if (base == "RegisterGame" && found == games_.end() && games_.size() < 128) {
        result = game_method(base, g);
        if (!result) {
            games_.emplace(target, g);
            if (!game_poll_)
                game_poll_ = g_timeout_add(
                    750,
                    +[](gpointer data) -> gboolean {
                        auto *self = static_cast<Portal *>(data);
                        self->release_games(nullptr, true);
                        if (self->games_.empty()) {
                            self->game_poll_ = 0;
                            return G_SOURCE_REMOVE;
                        }
                        return G_SOURCE_CONTINUE;
                    },
                    this);
        }
    } else if (base == "UnregisterGame" && found != games_.end() && found->second.owner == sender &&
               found->second.target.birth == g.target.birth &&
               found->second.requester.key() == g.requester.key()) {
        result = game_method(base, g);
        if (!result)
            games_.erase(found);
    }
    g_dbus_method_invocation_return_value(call, g_variant_new("(i)", result));
}

// One GeoClue client and one affirmative foreground choice per portal session.
// Position samples live only in this struct for threshold filtering.
struct GeoSession {
    std::string app, owner, request, client, pending;
    guint accuracy = 5, distance = 0, seconds = 0;
    bool started = false, active = false;
    gint64 last = 0;
    double lat = 0, lon = 0;
};
std::map<std::string, std::shared_ptr<GeoSession>> locations_;
std::shared_ptr<int> host_alive_ = std::make_shared<int>(0);
static double geo_distance(double lat, double lon, double a, double b)
{
    constexpr auto rad = 0.017453292519943295;
    auto x = std::sin((lat - a) * rad / 2), y = std::sin((lon - b) * rad / 2);
    auto h = x * x + std::cos(lat * rad) * std::cos(a * rad) * y * y;
    return 12742000. * std::asin(std::sqrt(std::clamp(h, 0., 1.)));
}
void location_update(const std::string &key, GeoSession &s, const char *path)
{
    if (!s.active) {
        s.pending = path;
        return;
    }
    auto now = g_get_monotonic_time();
    if (!geo_.ready() || !strcmp(path, "/") || (s.last && now - s.last < gint64(s.seconds) * 1000000))
        return;
    auto data = host_data(geo_, path, geo_fix);
    double lat, lon, accuracy;
    if (!data || !g_variant_lookup(data.get(), "Latitude", "d", &lat) ||
        !g_variant_lookup(data.get(), "Longitude", "d", &lon) ||
        !g_variant_lookup(data.get(), "Accuracy", "d", &accuracy) || !std::isfinite(lat) || !std::isfinite(lon) ||
        !std::isfinite(accuracy) || std::abs(lat) > 90 || std::abs(lon) > 180 || accuracy < 0)
        return;
    if (s.accuracy < 5) {
        // Do not emit finer coordinates or motion metadata even if the provider
        // returns more detail than requested. Filter distances on the same grid.
        constexpr double grids[] = {0, 1., .1, .01, .001};
        auto grid = grids[s.accuracy];
        lat = std::round(lat / grid) * grid;
        lon = std::round(lon / grid) * grid;
        accuracy = std::max(accuracy, 112000. * grid);
    }
    if (s.last && s.distance && geo_distance(lat, lon, s.lat, s.lon) < s.distance)
        return;
    s.last = now;
    s.lat = lat;
    s.lon = lon;
    GVariantBuilder values;
    g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
    for (auto &[name, value] : std::array<std::pair<const char *, double>, 3>{
             {{"Latitude", lat}, {"Longitude", lon}, {"Accuracy", accuracy}}})
        g_variant_builder_add(&values, "{sv}", name, g_variant_new_double(value));
    if (s.accuracy == 5)
        for (auto *name : {"Altitude", "Speed", "Heading"}) {
            double n;
            if (g_variant_lookup(data.get(), name, "d", &n) && std::isfinite(n))
                g_variant_builder_add(&values, "{sv}", name, g_variant_new_double(n));
        }
    guint64 t, us;
    if (g_variant_lookup(data.get(), "Timestamp", "(tt)", &t, &us) && us < 1000000)
        g_variant_builder_add(&values, "{sv}", "Timestamp", g_variant_new("(tt)", t, us));
    emit(s.owner.c_str(), desktop, geo_portal, "LocationUpdated", g_variant_new("(oa{sv})", key.c_str(), &values));
}
void subscribe_location()
{
    geo_.subscriptions.push_back(g_dbus_connection_signal_subscribe(
        geo_.bus, geo_.owner.c_str(), geo_client, "LocationUpdated", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *path, const char *, const char *, GVariant *params,
            gpointer data) {
            if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(oo)")))
                return;
            auto *self = static_cast<Portal *>(data);
            const char *fix;
            g_variant_get_child(params, 1, "&o", &fix);
            for (const auto &[key, s] : self->locations_)
                if (s->client == path)
                    self->location_update(key, *s, fix);
        },
        this, nullptr));
    geo_.subscriptions.push_back(g_dbus_connection_signal_subscribe(
        geo_.bus, geo_.owner.c_str(), props_iface, "PropertiesChanged", nullptr, geo_client,
        G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *path, const char *, const char *, GVariant *params,
            gpointer data) {
            if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv}as)")))
                return;
            Variant props(g_variant_get_child_value(params, 1), g_variant_unref);
            gboolean active;
            if (!g_variant_lookup(props.get(), "Active", "b", &active) || active)
                return;
            auto *self = static_cast<Portal *>(data);
            for (const auto &[key, s] : self->locations_)
                if (s->client == path && s->active)
                    return self->revoke_location(key);
        },
        this, nullptr));
}
void release_location(const std::string &key)
{
    auto it = locations_.find(key);
    if (it == locations_.end())
        return;
    auto s = it->second;
    locations_.erase(it);
    if (!s->request.empty())
        finish(s->request, 2);
    if (!s->client.empty() && geo_.bus && !g_dbus_connection_is_closed(geo_.bus)) {
        g_dbus_connection_call(geo_.bus, geo_.owner.c_str(), s->client.c_str(), geo_client, "Stop", nullptr,
                               nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr, nullptr);
        g_dbus_connection_call(geo_.bus, geo_.owner.c_str(), geo_.object, geo_.iface, "DeleteClient",
                               g_variant_new("(o)", s->client.c_str()), nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                               2000, nullptr, nullptr, nullptr);
    }
}
void revoke_location(std::string key)
{
    if (auto it = locations_.find(key); it != locations_.end()) {
        emit(it->second->owner.c_str(), key.c_str(), session, "Closed", g_variant_new("(a{sv})", nullptr));
        close_session(key);
    }
}
void cancel_location_request(const std::string &request)
{
    for (auto &[key, s] : locations_)
        if (s->request == request)
            return revoke_location(key);
}
struct GeoStart {
    Portal *portal;
    std::weak_ptr<int> alive;
    std::string key;
    std::weak_ptr<GeoSession> session;
};
void start_location(const std::string &key, const std::shared_ptr<GeoSession> &s)
{
    auto reply = hcall(geo_, "CreateClient", nullptr, "(o)");
    desk::check(bool(reply), "GeoClue refused client creation");
    const char *path;
    g_variant_get(reply.get(), "(&o)", &path);
    desk::check(strcmp(path, "/") &&
                    std::none_of(locations_.begin(), locations_.end(),
                                 [path](const auto &entry) { return entry.second->client == path; }),
                "Invalid GeoClue client");
    s->client = path;
    auto set = [&](const char *property, GVariant *value) {
        auto result = hcall(geo_.bus, geo_.owner.c_str(), path, props_iface, "Set",
                            g_variant_new("(ssv)", geo_client, property, value), "()");
        desk::check(bool(result), "GeoClue refused client options");
    };
    set("DesktopId", g_variant_new_string(s->app.c_str()));
    set("RequestedAccuracyLevel", g_variant_new_uint32(geo_accuracy_[s->accuracy]));
    set("DistanceThreshold", g_variant_new_uint32(s->distance));
    set("TimeThreshold", g_variant_new_uint32(s->seconds));
    g_dbus_connection_call(
        geo_.bus, geo_.owner.c_str(), path, geo_client, "Start", nullptr, G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 90000, nullptr,
        +[](GObject *bus, GAsyncResult *res, gpointer data) {
            std::unique_ptr<GeoStart> cb(static_cast<GeoStart *>(data));
            Variant r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), res, nullptr), g_variant_unref);
            auto s = cb->session.lock();
            if (!s || cb->alive.expired())
                return;
            auto *self = cb->portal;
            if (!r || !self->geo_.ready()) {
                self->finish(s->request, 2);
                return;
            }
            s->active = true;
            self->finish(std::exchange(s->request, {}), 0);
            if (!s->pending.empty())
                self->location_update(cb->key, *s, s->pending.c_str());
        },
        new GeoStart{this, host_alive_, key, s});
}
void location_request(const char *sender, const std::string &app, std::string_view method, GVariant *params,
                      GDBusMethodInvocation *call)
{
    if (!geo_.ready())
        return fail(call, "NotSupported", "No location backend");
    if (method == "CreateSession") {
        Variant options(g_variant_get_child_value(params, 0), g_variant_unref);
        auto key = handle("session", sender, token(options.get(), "session_handle_token"));
        if (sessions_.count(key))
            return fail(call, "Exists", "Session already exists");
        auto s = std::make_shared<GeoSession>();
        s->owner = sender;
        s->app = app;
        auto read = [&](const char *field, guint &n) {
            Variant value(g_variant_lookup_value(options.get(), field, nullptr), g_variant_unref);
            if (value) {
                validate_extra(g_variant_is_of_type(value.get(), G_VARIANT_TYPE_UINT32),
                               "Invalid location option");
                n = g_variant_get_uint32(value.get());
            }
        };
        read("distance-threshold", s->distance);
        read("time-threshold", s->seconds);
        read("accuracy", s->accuracy);
        if (!s->accuracy || s->accuracy > 5)
            return fail(call, "InvalidArgument", "Location accuracy must be 1 to 5");
        while (s->accuracy && geo_accuracy_[s->accuracy] > geo_level_)
            s->accuracy--;
        if (!s->accuracy)
            return fail(call, "NotSupported", "Requested accuracy unavailable");
        sessions_.emplace(key, Session{sender, register_interface(key, session)});
        locations_.emplace(key, s);
        return g_dbus_method_invocation_return_value(call, g_variant_new("(o)", key.c_str()));
    }
    const char *key, *parent;
    g_variant_get_child(params, 0, "&o", &key);
    g_variant_get_child(params, 1, "&s", &parent);
    auto it = locations_.find(key);
    if (it == locations_.end() || it->second->owner != sender || it->second->app != app)
        return denied(call);
    auto s = it->second;
    if (s->started)
        return fail(call, "NotAllowed", "Start is single use");
    Variant options(g_variant_get_child_value(params, 2), g_variant_unref);
    s->request = create_request(sender, options.get(), call);
    if (s->request.empty())
        return;
    s->started = true;
    auto &r = requests_.at(s->request);
    extra_dialog(r, "Share Linux location",
                 app + " requests your location for this Linux session. Choose a maximum precision.", "_Share");
    auto *choice = gtk_combo_box_text_new();
    constexpr std::array<const char *, 5> labels = {"Country", "City", "Neighborhood", "Street", "Exact"};
    for (guint i = 0; i < s->accuracy; i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(choice), labels[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(choice), s->accuracy > 1 ? 1 : 0);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(r.dialog))), choice);
    r.action = [this, choice, path = std::string(key), s](std::string req, int code) {
        if (code != GTK_RESPONSE_ACCEPT)
            return finish(req, 1);
        auto level = gtk_combo_box_get_active(GTK_COMBO_BOX(choice)) + 1;
        if (level < 1 || guint(level) > s->accuracy || !geo_.ready())
            return finish(req, 2);
        s->accuracy = level;
        auto &r = requests_.at(req);
        gtk_widget_hide(r.dialog);
        if (!s->client.empty())
            return;
        start_location(path, s);
    };
    present(s->request, parent);
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", s->request.c_str()));
}
void host_request(const char *sender, std::string_view iface, std::string_view method, GVariant *params,
                  GDBusMethodInvocation *call)
{
    auto identity = desk::identity(bus_, identities_, sender);
    auto app = desk::application(identity);
    if (app.empty())
        return fail(call, "NotAllowed", "A registered Flatpak is required");
    if (iface == rt_portal)
        schedule_thread(identity, app, method, params, call);
    else if (iface == game_portal)
        game_request(sender, identity, app, method, params, call);
    else
        location_request(sender, app, method, params, call);
}
