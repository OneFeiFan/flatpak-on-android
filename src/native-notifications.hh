#pragma once
#include "native-documents.hh"
#include <cmath>

namespace desk
{
constexpr auto notification = "org.freedesktop.portal.Notification";
constexpr auto daemon_name = "org.freedesktop.Notifications";
constexpr auto daemon_path = "/org/freedesktop/Notifications";
using Var = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
inline Obj<GdkPixbuf> png_icon(GBytes *bytes, int size)
{
    gsize n;
    auto *raw = static_cast<const char *>(g_bytes_get_data(bytes, &n));
    if (n < 24 || n > 2097152 || memcmp(raw, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16))
        return {nullptr, g_object_unref};
    for (int off : {16, 20}) {
        guint32 length;
        memcpy(&length, raw + off, 4);
        if (!length || GUINT32_FROM_BE(length) > 1024)
            return {nullptr, g_object_unref};
    }
    Obj<GInputStream> stream(g_memory_input_stream_new_from_bytes(bytes), g_object_unref);
    return {gdk_pixbuf_new_from_stream_at_scale(stream.get(), size, size, true, nullptr, nullptr), g_object_unref};
}
inline Var option(GVariant *dict, const char *key, const GVariantType *type = nullptr)
{
    return {g_variant_lookup_value(dict, key, type), g_variant_unref};
}
inline string text(GVariant *dict, const char *name, const string &fallback = {})
{
    auto v = option(dict, name);
    if (!v)
        return fallback;
    if (!g_variant_is_of_type(v.get(), G_VARIANT_TYPE_STRING))
        throw std::invalid_argument("Expected notification string");
    return g_variant_get_string(v.get(), nullptr);
}
inline string ding()
{
    string pcm = "RIFF";
    auto append = [&](unsigned n, unsigned count = 2) {
        for (unsigned i = 0; i < count; ++i)
            pcm += char(n >> (8 * i));
    };
    append(6436, 4);
    pcm += "WAVEfmt ";
    append(16, 4);
    append(1);
    append(1);
    append(16000, 4);
    append(32000, 4);
    append(2);
    append(16);
    pcm += "data";
    append(6400, 4);
    for (int i = 0; i < 3200; i++)
        append(unsigned(std::lround(3800 * (1 - i / 3200.) * std::sin(2 * G_PI * 700 * i / 16000))));
    return pcm;
}
struct Notifications {
    GDBusConnection *bus;
    fs::path work, ids, sound_dir;
    bool enforce;
    guint subscription = 0;
    struct Action {
        string app, sender, id, name;
        Var target{nullptr, g_variant_unref};
    };
    struct Item {
        guint number = 0;
        std::map<string, Action> actions;
    };
    std::map<std::pair<string, string>, Item> items;
    struct Start {
        std::vector<Action> actions;
        gint64 until;
    };
    std::map<string, Start> waiting;
    guint timer = 0;
    Notifications(GDBusConnection *connection, fs::path base, fs::path dir, fs::path audio, bool permissions)
        : bus(connection), work(base), ids(dir), sound_dir(audio), enforce(permissions)
    {
        subscription = g_dbus_connection_signal_subscribe(
            bus, daemon_name, daemon_name, nullptr, daemon_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            +[](GDBusConnection *, const char *, const char *, const char *, const char *name, GVariant *args,
                gpointer data) {
                try {
                    static_cast<Notifications *>(data)->signal(name, args);
                } catch (const std::exception &e) {
                    g_printerr("Notification: %s\n", e.what());
                }
            },
            this, nullptr);
    }
    ~Notifications()
    {
        g_dbus_connection_signal_unsubscribe(bus, subscription);
        if (timer)
            g_source_remove(timer);
    }
    void sound(GVariant *dict, GDBusMethodInvocation *call)
    {
        if (sound_dir.empty())
            return;
        int count = 0;
        for (auto &f : fs::directory_iterator(sound_dir))
            if (f.path().extension() == ".ready" && ++count >= 8)
                return;
        auto v = option(dict, "sound");
        string ext = "wav", audio;
        if (!v || g_variant_is_of_type(v.get(), G_VARIANT_TYPE_STRING)) {
            if (v && string(g_variant_get_string(v.get(), nullptr)) != "default")
                return;
            audio = ding();
        } else if (g_variant_is_of_type(v.get(), G_VARIANT_TYPE("(sv)"))) {
            const char *kind;
            GVariant *inner;
            g_variant_get(v.get(), "(&sv)", &kind, &inner);
            Var data(inner, g_variant_unref);
            if (string(kind) != "file-descriptor" || !g_variant_is_of_type(inner, G_VARIANT_TYPE_HANDLE))
                return;
            Fd f(Shared::extract(call, g_variant_get_handle(inner)));
            constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
            int seals = fcntl(f.n, F_GET_SEALS);
            if (seals < 0 || (seals & required) != required)
                return;
            audio.resize(2 * 1024 * 1024 + 1);
            ssize_t n = pread(f.n, audio.data(), audio.size(), 0);
            if (n < 12 || n >= ssize_t(audio.size()))
                return;
            audio.resize(n);
            if (audio.substr(0, 4) == "OggS")
                ext = "ogg";
            else if (audio.substr(0, 4) != "RIFF" || audio.substr(8, 4) != "WAVE")
                return;
        } else
            return;
        save(sound_dir / (take(g_uuid_string_random()) + "." + ext + ".ready"), audio);
    }
    static GVariant *arguments(const Action &a)
    {
        GVariantBuilder targets;
        g_variant_builder_init(&targets, G_VARIANT_TYPE("av"));
        if (a.target)
            g_variant_builder_add(&targets, "v", a.target.get());
        return g_variant_builder_end(&targets);
    }
    void deliver(const Action &a, const string &destination)
    {
        string path = "/" + a.app;
        std::replace(path.begin(), path.end(), '.', '/');
        std::replace(path.begin(), path.end(), '-', '_');
        g_dbus_connection_call(
            bus, destination.c_str(), path.c_str(), "org.freedesktop.Application", "ActivateAction",
            g_variant_new("(s@ava{sv})", a.name.c_str() + 4, arguments(a), nullptr), nullptr,
            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
            +[](GObject *obj, GAsyncResult *res, gpointer data) {
                std::unique_ptr<string> name(static_cast<string *>(data));
                Var reply(g_dbus_connection_call_finish(G_DBUS_CONNECTION(obj), res, nullptr), g_variant_unref);
                g_print("NotificationAction%s %s\n", reply ? "Delivered" : "Failed", name->c_str());
            },
            new string("app=" + a.app + " action='" + a.name.substr(4) + "'"));
    }
    void owner_changed(const string &name, const string &owner)
    {
        if (name == daemon_name)
            items.clear();
        auto p = waiting.find(name);
        if (owner.empty() || p == waiting.end())
            return;
        for (auto &action : p->second.actions)
            deliver(action, owner);
        waiting.erase(p);
    }
    void invoke(const Action &a)
    {
        if (a.app.empty() || a.name.find("app.") != 0) {
            g_dbus_connection_emit_signal(
                bus, a.sender.c_str(), "/org/freedesktop/portal/desktop", notification, "ActionInvoked",
                g_variant_new("(ss@av)", a.id.c_str(), a.name.c_str(), arguments(a)), nullptr);
            return;
        }
        Var owner(g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "GetNameOwner",
                                              g_variant_new("(s)", a.app.c_str()), G_VARIANT_TYPE("(s)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, nullptr),
                  g_variant_unref);
        if (owner) {
            const char *name;
            g_variant_get(owner.get(), "(&s)", &name);
            deliver(a, name);
            return;
        }
        auto &start = waiting[a.app];
        start.actions.push_back({a.app, a.sender, a.id, a.name,
                                 Var(a.target ? g_variant_ref(a.target.get()) : nullptr, g_variant_unref)});
        if (start.actions.size() > 1)
            return;
        start.until = g_get_monotonic_time() + 30000000;
        if (!timer)
            timer = g_timeout_add_seconds(
                1,
                +[](gpointer data) -> gboolean {
                    auto &n = *static_cast<Notifications *>(data);
                    for (auto it = n.waiting.begin(); it != n.waiting.end();) {
                        if (it->second.until < g_get_monotonic_time())
                            it = n.waiting.erase(it);
                        else
                            ++it;
                    }
                    if (n.waiting.empty()) {
                        n.timer = 0;
                        return G_SOURCE_REMOVE;
                    }
                    return G_SOURCE_CONTINUE;
                },
                this);
        GError *err = nullptr;
        auto helper = work / "broker/flatpak-compat-desktop";
        if (fs::exists(work / "app-activations" / (a.app + ".json")) && fs::exists(helper)) {
            Obj<GSubprocess> process(g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &err, helper.c_str(), "--work",
                                                      work.c_str(), "activate", a.app.c_str(), nullptr),
                                     g_object_unref);
        } else {
            Obj<GDesktopAppInfo> info(g_desktop_app_info_new((a.app + ".desktop").c_str()), g_object_unref);
            if (info)
                g_app_info_launch(G_APP_INFO(info.get()), nullptr, nullptr, &err);
            else {
                waiting.erase(a.app);
                return;
            }
        }
        if (err)
            waiting.erase(a.app);
        success(err);
        g_print("NotificationApplicationStarted app=%s\n", a.app.c_str());
    }
    void signal(const string &name, GVariant *args)
    {
        if (name != "ActionInvoked" && name != "NotificationClosed")
            return;
        guint id;
        g_variant_get_child(args, 0, "u", &id);
        for (auto it = items.begin(); it != items.end(); ++it)
            if (it->second.number == id) {
                if (name == "NotificationClosed") {
                    items.erase(it);
                    return;
                }
                const char *key;
                g_variant_get_child(args, 1, "&s", &key);
                auto found = it->second.actions.find(key);
                if (found != it->second.actions.end())
                    invoke(found->second);
                return;
            }
    }
    void handle(const char *sender, std::string_view method, GVariant *args, GDBusMethodInvocation *call)
    {
        const char *id;
        g_variant_get_child(args, 0, "&s", &id);
        auto app = application(identity(bus, ids, sender));
        auto key = std::make_pair(app.empty() ? string(sender) : app, string(id));
        auto old = items.find(key);
        guint number = old == items.end() ? 0 : old->second.number;
        GError *err = nullptr;
        if (method == "RemoveNotification") {
            if (number) {
                Var r(g_dbus_connection_call_sync(bus, daemon_name, daemon_path, daemon_name, "CloseNotification",
                                                  g_variant_new("(u)", number), nullptr, G_DBUS_CALL_FLAGS_NONE,
                                                  5000, nullptr, &err),
                      g_variant_unref);
                success(err);
                items.erase(key);
            }
        } else {
            if (enforce && (app.empty() || permission_value(bus, "notifications", "notification", app) == "no")) {
                g_print("NotificationDenied app=%s\n", app.c_str());
                g_dbus_method_invocation_return_value(call, nullptr);
                return;
            }
            Var data(g_variant_get_child_value(args, 1), g_variant_unref);
            auto *d = data.get();
            string label = app.empty() ? "Linux application" : app;
            auto title = text(d, "title", label), body = text(d, "body"), priority = text(d, "priority", "normal");
            Item item;
            Args buttons;
            auto add = [&](string key, string label, GVariant *v, const char *action, const char *target) {
                auto name = text(v, action);
                if (name.empty() || label.empty())
                    return;
                item.actions.emplace(key, Action{app, sender, id, name, option(v, target)});
                buttons.push_back(key);
                buttons.push_back(label);
            };
            add("default", "Open", d, "default-action", "default-action-target");
            auto choices = option(d, "buttons", G_VARIANT_TYPE("aa{sv}"));
            if (choices)
                for (gsize i = 0; i < std::min<gsize>(12, g_variant_n_children(choices.get())); ++i) {
                    Var button(g_variant_get_child_value(choices.get(), i), g_variant_unref);
                    add("button-" + std::to_string(i), text(button.get(), "label"), button.get(), "action",
                        "target");
                }
            string icon;
            auto serialized = option(d, "icon", G_VARIANT_TYPE("(sv)"));
            Obj<GIcon> image(serialized ? g_icon_deserialize(serialized.get()) : nullptr, g_object_unref);
            if (image && G_IS_THEMED_ICON(image.get()))
                for (auto n = g_themed_icon_get_names(G_THEMED_ICON(image.get())); *n; ++n)
                    if (valid_id(*n)) {
                        icon = *n;
                        break;
                    }
            GVariantBuilder hints, actions;
            g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
            if (image && G_IS_BYTES_ICON(image.get())) {
                auto pix = png_icon(g_bytes_icon_get_bytes(G_BYTES_ICON(image.get())), 128);
                if (pix) {
                    auto p = pix.get();
                    auto data = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, gdk_pixbuf_get_pixels(p),
                                                          gdk_pixbuf_get_byte_length(p), 1);
                    g_variant_builder_add(&hints, "{sv}", "image-data",
                                          g_variant_new("(iiibii@ay)", gdk_pixbuf_get_width(p),
                                                        gdk_pixbuf_get_height(p), gdk_pixbuf_get_rowstride(p),
                                                        gdk_pixbuf_get_has_alpha(p), 8,
                                                        gdk_pixbuf_get_n_channels(p), data));
                }
            }
            for (auto &value : buttons)
                g_variant_builder_add(&actions, "s", value.c_str());
            g_variant_builder_add(&hints, "{sv}", "urgency",
                                  g_variant_new_byte(priority == "low"                              ? 0
                                                     : (priority == "high" || priority == "urgent") ? 2
                                                                                                    : 1));
            auto params =
                g_variant_new("(susssasa{sv}i)", label.c_str(), number, icon.c_str(),
                              take(g_markup_escape_text(title.c_str(), -1)).c_str(),
                              take(g_markup_escape_text(body.c_str(), -1)).c_str(), &actions, &hints, -1);
            Var r(g_dbus_connection_call_sync(bus, daemon_name, daemon_path, daemon_name, "Notify", params,
                                              G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err),
                  g_variant_unref);
            success(err);
            g_variant_get(r.get(), "(u)", &item.number);
            g_print("AddNotification app=%s id=%u replaces=%u\n", label.c_str(), item.number, number);
            items[key] = std::move(item);
            if (!number && (priority != "low" || option(d, "sound")))
                try {
                    sound(d, call);
                } catch (const std::exception &e) {
                    g_printerr("Notification sound: %s\n", e.what());
                }
        }
        g_dbus_method_invocation_return_value(call, nullptr);
    }
};
} // namespace desk
