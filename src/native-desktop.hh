#pragma once
#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>
#include <json-c/json.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace desk
{
namespace fs = std::filesystem;
using std::string;
using Args = std::vector<string>;
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
using Key = std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)>;
template <typename T> using Obj = std::unique_ptr<T, decltype(&g_object_unref)>;
inline string take(char *v)
{
    std::unique_ptr<char, decltype(&g_free)> p(v, g_free);
    return v ? v : "";
}
inline void check(bool ok, const string &what)
{
    if (!ok)
        throw std::runtime_error(what);
}
inline void success(GError *err)
{
    if (err) {
        std::unique_ptr<GError, decltype(&g_error_free)> own(err, g_error_free);
        throw std::runtime_error(err->message);
    }
}
inline bool valid_id(const string &id)
{
    return id.size() <= 255 && !id.empty() && id.front() != '.' && id.back() != '.' &&
           id.find("..") == string::npos &&
           id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") ==
               string::npos;
}
inline bool app_id(const string &a) { return valid_id(a) && std::count(a.begin(), a.end(), '.') >= 2; }
inline bool desktop_id(const string &a)
{
    return valid_id(a) && a.size() > 8 && a.compare(a.size() - 8, 8, ".desktop") == 0;
}
inline bool within(const fs::path &p, const fs::path &root)
{
    auto rel = p.lexically_relative(root);
    return !root.empty() && !rel.empty() && *rel.begin() != "..";
}
inline Json record() { return {json_object_new_object(), json_object_put}; }
inline Json parse(const string &s)
{
    Json j(json_tokener_parse(s.c_str()), json_object_put);
    check(bool(j), "Invalid JSON");
    return j;
}
inline Json load(const fs::path &p)
{
    gchar *data = nullptr;
    GError *e = nullptr;
    g_file_get_contents(p.c_str(), &data, nullptr, &e);
    success(e);
    return parse(take(data));
}
inline void save(const fs::path &p, const string &s)
{
    fs::create_directories(p.parent_path());
    GError *e = nullptr;
    g_file_set_contents_full(p.c_str(), s.data(), s.size(), G_FILE_SET_CONTENTS_CONSISTENT, 0600, &e);
    success(e);
}
inline void save(const fs::path &p, const Json &j)
{
    save(p, json_object_to_json_string_ext(j.get(), JSON_C_TO_STRING_PLAIN));
}
inline void put(Json &j, const char *k, const string &s)
{
    json_object_object_add(j.get(), k, json_object_new_string(s.c_str()));
}
inline void put(Json &j, const char *k, const Args &a)
{
    auto *v = json_object_new_array();
    for (const auto &s : a)
        json_object_array_add(v, json_object_new_string(s.c_str()));
    json_object_object_add(j.get(), k, v);
}
inline void boolean(Json &j, const char *k, bool value)
{
    json_object_object_add(j.get(), k, json_object_new_boolean(value));
}
inline bool flag(const Json &j, const char *k)
{
    return json_object_get_boolean(json_object_object_get(j.get(), k));
}
inline string str(json_object *v)
{
    check(json_object_is_type(v, json_type_string), "Expected a string");
    string s = json_object_get_string(v);
    check(s.size() == size_t(json_object_get_string_len(v)), "NUL in argument");
    return s;
}
inline string get(const Json &j, const char *k) { return str(json_object_object_get(j.get(), k)); }
inline Args list(const Json &j, const char *k = nullptr)
{
    auto *a = k ? json_object_object_get(j.get(), k) : j.get();
    check(json_object_is_type(a, json_type_array), "Expected argument list");
    Args result;
    for (size_t i = 0; i < json_object_array_length(a); ++i)
        result.push_back(str(json_object_array_get_idx(a, i)));
    return result;
}
inline Key keyfile(const fs::path &p)
{
    Key key(g_key_file_new(), g_key_file_unref);
    GError *e = nullptr;
    g_key_file_load_from_file(key.get(), p.c_str(), G_KEY_FILE_KEEP_TRANSLATIONS, &e);
    success(e);
    return key;
}
constexpr const char *entry = "Desktop Entry";
inline string field(const Key &k, const char *name)
{
    return take(g_key_file_get_string(k.get(), entry, name, nullptr));
}
inline GtkWidget *app_dialog(const string &type, const string &label)
{
    auto *dialog = gtk_app_chooser_dialog_new_for_content_type(nullptr, GTK_DIALOG_MODAL, type.c_str());
    gtk_window_set_title(GTK_WINDOW(dialog), "Open With");
    auto *chooser = GTK_APP_CHOOSER_DIALOG(dialog);
    gtk_app_chooser_dialog_set_heading(
        chooser, ("Open " + take(g_markup_escape_text(label.c_str(), -1)) + " with").c_str());
    gtk_app_chooser_widget_set_show_default(GTK_APP_CHOOSER_WIDGET(gtk_app_chooser_dialog_get_widget(chooser)),
                                            true);
    auto *remember = gtk_check_button_new_with_mnemonic("_Use as the default for this file type");
    gtk_box_pack_end(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), remember, false, false, 8);
    g_object_set_data(G_OBJECT(dialog), "remember", remember);
    return dialog;
}
inline string content_type(const fs::path &p)
{
    Obj<GFile> f(g_file_new_for_path(p.c_str()), g_object_unref);
    GError *e = nullptr;
    Obj<GFileInfo> info(
        g_file_query_info(f.get(), G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE, nullptr, &e),
        g_object_unref);
    success(e);
    auto *v = g_file_info_get_content_type(info.get());
    return v ? v : "application/octet-stream";
}
inline void launch(GAppInfo *app, const string &uri, const string &type, GtkWidget *dialog = nullptr)
{
    check(app, "No application selected");
    GList item{const_cast<char *>(uri.c_str()), nullptr, nullptr};
    Obj<GdkAppLaunchContext> ctx(gdk_display_get_app_launch_context(gdk_display_get_default()), g_object_unref);
    GError *e = nullptr;
    g_app_info_launch_uris(app, &item, G_APP_LAUNCH_CONTEXT(ctx.get()), &e);
    success(e);
    if (dialog &&
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_object_get_data(G_OBJECT(dialog), "remember")))) {
        g_app_info_set_as_default_for_type(app, type.c_str(), &e);
        success(e);
    }
}
inline void validate_cmd(const Args &args)
{
    if (args.empty())
        return;
    size_t size = 0;
    for (auto &a : args)
        size += a.size();
    auto &cmd = args[0];
    check(args.size() <= 64 && size <= 8192 && !cmd.empty() &&
              cmd.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_/.+-") ==
                  string::npos &&
              (cmd.find('/') == string::npos || cmd.rfind("/app/", 0) == 0 || cmd.rfind("/usr/", 0) == 0) &&
              cmd.find("//") == string::npos && cmd.back() != '/',
          "Invalid Flatpak command");
    for (auto &part : fs::path(cmd))
        check(part != ".." && part != ".", "Invalid command path");
}
inline fs::path startup_path(const fs::path &work, const string &app)
{
    check(app_id(app), "Invalid application ID");
    return work / "permission-data/autostart" / (app + ".json");
}
inline string permission_value(GDBusConnection *bus, const string &table, const string &key, const string &app)
{
    constexpr auto name = "org.freedesktop.impl.portal.PermissionStore";
    std::unique_ptr<GVariant, decltype(&g_variant_unref)> v(
        g_dbus_connection_call_sync(bus, name, "/org/freedesktop/impl/portal/PermissionStore", name, "Lookup",
                                    g_variant_new("(ss)", table.c_str(), key.c_str()), G_VARIANT_TYPE("(a{sas}v)"),
                                    G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
        g_variant_unref);
    if (!v)
        return {};
    auto *dict = g_variant_get_child_value(v.get(), 0);
    auto *r = g_variant_lookup_value(dict, app.c_str(), G_VARIANT_TYPE_STRING_ARRAY);
    g_variant_unref(dict);
    if (!r)
        return {};
    const char *value = "";
    if (g_variant_n_children(r) == 1)
        g_variant_get_child(r, 0, "&s", &value);
    string result = value;
    g_variant_unref(r);
    return result;
}
} // namespace desk
