#include "native-documents.hh"
#include "native-gpu.hh"
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <cstdio>
#include <set>
#include <map>
#include <iostream>

namespace
{
using namespace desk;
fs::path work = "/work", self;
string xml(const string &s) { return take(g_markup_escape_text(s.c_str(), -1)); }
string quoted(const string &s) { return take(g_shell_quote(s.c_str())); }
string helper() { return quoted(self) + " --work " + quoted(work); }
string exec_quote(const string &s)
{
    string out = "\"";
    for (char c : s) {
        if (c == '%')
            out += '%';
        if (c == '"' || c == '\\' || c == '$' || c == '\x60')
            out += '\\';
        out += c;
    }
    return out + '"';
}
struct Lock {
    int fd;
    explicit Lock(const fs::path &dir)
    {
        fs::create_directories(dir);
        fd = open((dir / "refresh.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        check(fd >= 0 && flock(fd, LOCK_EX) == 0, "Cannot lock catalog");
    }
    ~Lock() { close(fd); }
};
std::vector<fs::path> paths(const fs::path &dir)
{
    std::vector<fs::path> out;
    if (fs::is_directory(dir))
        for (auto &item : fs::directory_iterator(dir))
            out.push_back(item.path());
    std::sort(out.begin(), out.end());
    return out;
}
Args split(const string &s)
{
    char **v = nullptr;
    int n = 0;
    GError *e = nullptr;
    g_shell_parse_argv(s.c_str(), &n, &v, &e);
    success(e);
    Args a(v, v + n);
    g_strfreev(v);
    return a;
}
bool file_field(const string &s) { return s == "%F" || s == "%f" || s == "%U" || s == "%u"; }
fs::path exported(const fs::path &file, const fs::path &checkout, const fs::path &objects)
{
    auto p = fs::canonical(file);
    check(fs::is_regular_file(p) && (within(p, checkout) || within(p, objects)), "Export outside deployment");
    return p;
}
void write_record(const fs::path &dir, const string &id, const string &profile, const Args &command)
{
    check(app_id(id) && !command.empty() && fs::path(command[0]).is_absolute() &&
              std::find(command.begin(), command.end(), id) != command.end(),
          "Invalid launch record");
    auto j = record();
    put(j, "command", command);
    put(j, "profile", profile);
    save(dir / (id + ".json"), j);
}
void publish(const fs::path &dest, const fs::path &installation, const string &id, const string &profile,
             const Args &command, bool keep)
{
    auto app = fs::canonical(installation / "app" / id), checkout = fs::canonical(app / "current/active");
    check(within(checkout, app) && within(app, fs::canonical(installation) / "app"), "Invalid Flatpak checkout");
    auto root = checkout / "export/share", objects = fs::weakly_canonical(installation / "repo/objects");
    for (auto &file : paths(root / "applications"))
        try {
            string name = file.filename(), stem = file.stem();
            if (!desktop_id(name) || stem.find(id) != 0 ||
                (stem.size() > id.size() && stem[id.size()] != '.' && stem[id.size()] != '-'))
                continue;
            Key k = keyfile(exported(file, checkout, objects));
            if (field(k, "Type") != "Application")
                continue;
            auto words = split(field(k, "Exec"));
            if (words.size() < 3 || (words[0] != "/usr/bin/flatpak" && words[0] != "flatpak") || words[1] != "run")
                continue;
            auto pos = std::find(words.begin() + 2, words.end(), id);
            if (pos == words.end())
                continue;
            Args cmd = command, args, schemes;
            string code;
            auto opt = [](const string &s) { return s.find("--command=") == 0; };
            auto end = std::find(cmd.begin(), cmd.end(), id), option = std::find_if(words.begin() + 2, pos, opt);
            if (keep && option != pos && std::none_of(cmd.begin(), end, opt))
                cmd.insert(end, *option);
            for (auto it = pos + 1; it != words.end(); ++it) {
                if (*it == "@@" || *it == "@@u")
                    continue;
                if (file_field(*it)) {
                    check(code.empty(), "Multiple file fields");
                    code = *it;
                } else
                    check(it->find('%') == string::npos, "Unsupported Exec field");
                args.push_back(*it);
            }
            auto types = field(k, "MimeType");
            std::unique_ptr<char *, decltype(&g_strfreev)> mime(g_strsplit(types.c_str(), ";", -1), g_strfreev);
            for (char **p = mime.get(); *p; ++p)
                if (g_str_has_prefix(*p, "x-scheme-handler/"))
                    schemes.emplace_back(*p + 17);
            auto j = record();
            put(j, "app", id);
            put(j, "profile", profile);
            put(j, "command", cmd);
            put(j, "arguments", args);
            put(j, "schemes", schemes);
            string exec = exec_quote(self) + " --work " + exec_quote(work) + " open " + name +
                          (code.empty() ? "" : " " + code);
            g_key_file_set_string(k.get(), entry, "Exec", exec.c_str());
            g_key_file_set_boolean(k.get(), entry, "DBusActivatable", false);
            for (auto key : {"Actions", "TryExec", "Path"})
                g_key_file_remove_key(k.get(), entry, key, nullptr);
            if (code.empty())
                g_key_file_remove_key(k.get(), entry, "MimeType", nullptr);
            auto **groups = g_key_file_get_groups(k.get(), nullptr);
            for (char **p = groups; *p; ++p)
                if (string(*p) != entry)
                    g_key_file_remove_group(k.get(), *p, nullptr);
            g_strfreev(groups);
            save(dest / "app-handlers" / name, j);
            save(dest / "share/applications" / name, take(g_key_file_to_data(k.get(), nullptr, nullptr)));
            auto icon = field(k, "Icon");
            if (valid_id(icon))
                for (auto &theme : paths(root / "icons"))
                    for (auto &size : paths(theme)) {
                        for (auto ext : {".png", ".svg", ".svgz", ".xpm"}) {
                            auto asset = size / "apps" / (icon + ext);
                            if (!fs::exists(asset))
                                continue;
                            auto to = dest / "share" / asset.lexically_relative(root);
                            fs::create_directories(to.parent_path());
                            fs::copy_file(exported(asset, checkout, objects), to,
                                          fs::copy_options::overwrite_existing);
                        }
                    }
        } catch (const std::exception &e) {
            g_printerr("%s: %s\n", file.c_str(), e.what());
        }
}
void index_mime(const fs::path &base)
{
    auto dir = base / "share/applications";
    std::map<string, string> cache;
    for (auto &p : paths(dir))
        if (desktop_id(p.filename())) {
            auto m = field(keyfile(p), "MimeType");
            std::unique_ptr<char *, decltype(&g_strfreev)> types(g_strsplit(m.c_str(), ";", -1), g_strfreev);
            for (char **v = types.get(); *v; ++v)
                if (g_regex_match_simple("^[A-Za-z0-9!#$&^_.+-]+/[A-Za-z0-9!#$&^_.+-]+$", *v,
                                         GRegexCompileFlags(0), GRegexMatchFlags(0)))
                    cache[*v] += p.filename().string() + ";";
        }
    string s = "[MIME Cache]\n";
    for (auto &[type, names] : cache)
        s += type + "=" + names + "\n";
    save(dir / "mimeinfo.cache", s);
}
void prepare(const string &profiles, const Args &command)
{
    auto catalog = work / "catalog";
    Lock lock(catalog);
    auto config = record();
    put(config, "profiles", split(profiles));
    put(config, "command", command);
    save(catalog / "config.json", config);
    for (auto sub : {"app-activations", "app-handlers", "share/applications", "share/icons"}) {
        auto link = work / sub, target = (catalog / "current" / sub).lexically_relative(link.parent_path());
        fs::create_directories(link.parent_path());
        if (fs::is_symlink(link) && fs::read_symlink(link) == target)
            continue;
        fs::create_directory_symlink(target, link);
    }
    auto rc = work / "config/openbox/rc.xml";
    if (!fs::exists(rc))
        rc = "/etc/xdg/openbox/rc.xml";
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        fs::exists(rc) ? xmlReadFile(rc.c_str(), nullptr, XML_PARSE_NONET) : xmlNewDoc(BAD_CAST "1.0"),
        xmlFreeDoc);
    check(bool(doc), "Could not parse Openbox configuration");
    auto *root = xmlDocGetRootElement(doc.get());
    if (!root) {
        root = xmlNewNode(nullptr, BAD_CAST "openbox_config");
        xmlDocSetRootElement(doc.get(), root);
        xmlSetNs(root, xmlNewNs(root, BAD_CAST "http://openbox.org/3.4/rc", nullptr));
    }
    auto *menu = xmlFirstElementChild(root);
    while (menu && !xmlStrEqual(menu->name, BAD_CAST "menu"))
        menu = xmlNextElementSibling(menu);
    if (!menu)
        menu = xmlNewChild(root, nullptr, BAD_CAST "menu", nullptr);
    for (auto *node = menu->children; node;) {
        auto *next = node->next;
        if (xmlStrEqual(node->name, BAD_CAST "file")) {
            xmlUnlinkNode(node);
            xmlFreeNode(node);
        }
        node = next;
    }
    xmlNewTextChild(menu, nullptr, BAD_CAST "file", BAD_CAST(catalog / "menu.xml").c_str());
    xmlChar *data = nullptr;
    int size = 0;
    xmlDocDumpMemoryEnc(doc.get(), &data, &size, "UTF-8");
    check(data && size > 0, "Could not write Openbox config");
    string document((char *)data, size);
    xmlFree(data);
    save(catalog / "rc.xml", document);
    string s = "<openbox_menu xmlns=\"http://openbox.org/3.4/menu\"><menu id=\"root-menu\" label=\"Desktop\">";
    s += "<menu id=\"installed-flatpaks\" label=\"Flatpak Applications\" execute=\"" + xml(helper() + " menu") +
         "\"/>";
    s += "<item label=\"Startup Applications\"><action name=\"Execute\"><command>" +
         xml(helper() + " startup-settings") + "</command></action></item>";
    if (fs::exists("/usr/bin/lxterminal"))
        s += "<item label=\"Terminal\"><action name=\"Execute\"><command>/usr/bin/env GTK_USE_PORTAL=0 "
             "SHELL=/bin/bash FLATPAK_USER_DIR=" +
             xml(quoted(work / "installed/flatpak")) +
             " /usr/bin/lxterminal --no-remote --command=/bin/bash</command></action></item>";
    save(catalog / "menu.xml",
         s + "<item label=\"Exit desktop\"><action name=\"Exit\"/></item></menu></openbox_menu>\n");
}
void refresh()
{
    auto catalog = work / "catalog";
    Lock lock(catalog);
    auto config = load(catalog / "config.json");
    auto current = catalog / "current";
    fs::path previous;
    if (fs::is_symlink(current))
        previous = fs::read_symlink(current);
    string pattern = catalog / "index-XXXXXX";
    check(g_mkdtemp(pattern.data()), "Cannot create catalog");
    fs::path stage = pattern, link = pattern + ".current";
    try {
        for (auto sub : {"app-activations", "app-handlers", "share/applications", "share/icons"})
            fs::create_directories(stage / sub);
        std::set<string> seen;
        for (auto &profile : list(config, "profiles")) {
            fs::path installation = fs::path(profile) / "flatpak";
            for (auto &app : paths(installation / "app")) {
                string id = app.filename();
                if (!app_id(id) || !fs::is_directory(app / "current/active/files") || !seen.insert(id).second)
                    continue;
                auto rule = catalog / "rules" / (id + ".json");
                Args cmd;
                if (fs::exists(rule))
                    cmd = list(load(rule), "command");
                else {
                    cmd = list(config, "command");
                    cmd.push_back(id);
                }
                if (fs::is_directory(work / "document-copies")) {
                    auto dir = work / "document-copies" / id;
                    fs::create_directories(dir);
                    cmd.insert(std::find(cmd.begin(), cmd.end(), id), "--filesystem=" + dir.string());
                }
                write_record(stage / "app-activations", id, profile, cmd);
                try {
                    publish(stage, installation, id, profile, cmd, true);
                } catch (const std::exception &e) {
                    g_printerr("%s: %s\n", id.c_str(), e.what());
                }
            }
        }
        index_mime(stage);
        fs::create_directory_symlink(stage.filename(), link);
        fs::rename(link, current);
    } catch (...) {
        fs::remove(link);
        fs::remove_all(stage);
        throw;
    }
    if (previous == previous.filename() && previous.string().size() == 12 &&
        previous.string().find("index-") == 0 && previous != stage.filename())
        fs::remove_all(catalog / previous);
}
void menu()
{
    std::vector<std::pair<string, string>> entries;
    for (auto &p : paths(work / "share/applications"))
        if (desktop_id(p.filename())) {
            auto k = keyfile(p);
            if (g_key_file_get_boolean(k.get(), entry, "Hidden", nullptr) ||
                g_key_file_get_boolean(k.get(), entry, "NoDisplay", nullptr))
                continue;
            auto name = take(g_key_file_get_locale_string(k.get(), entry, "Name", nullptr, nullptr));
            entries.emplace_back(name.empty() ? p.stem().string() : name, p.filename());
        }
    std::sort(entries.begin(), entries.end(),
              [](auto &a, auto &b) { return g_utf8_collate(a.first.c_str(), b.first.c_str()) < 0; });
    std::cout << "<openbox_pipe_menu>";
    for (auto &[label, id] : entries)
        std::cout << "<item label=\"" << xml(label) << "\"><action name=\"Execute\"><command>"
                  << xml(helper() + " menu-launch " + id) << "</command></action></item>";
    std::cout << "<separator/><item label=\"Refresh applications\"><action name=\"Execute\"><command>"
              << xml(helper() + " refresh") << "</command></action></item></openbox_pipe_menu>\n";
}

fs::path local_file(const string &value, const string &id = {})
{
    fs::path path = value;
    if (g_uri_peek_scheme(value.c_str())) {
        char *host = nullptr;
        GError *e = nullptr;
        check(value.find_first_of("?#") == string::npos, "Local file URI required");
        path = take(g_filename_from_uri(value.c_str(), &host, &e));
        success(e);
        auto authority = take(host);
        check(authority.empty() || authority == "localhost", "Local file URI required");
    }
    path = fs::canonical(path);
    check(fs::is_regular_file(path) || fs::is_directory(path), "Unsupported file");
    if (within(path, fs::canonical(work / "linux-files")))
        return path;
    if (!id.empty() && fs::is_regular_file(path) && fs::is_directory(work / "document-copies" / id)) {
        if (within(path, copies(work, id)))
            return path;
        if (fs::is_directory(work / "desktop-files")) {
            Documents docs;
            docs.work = work;
            docs.root = fs::canonical(work / "desktop-files");
            return docs.export_file(id, path, false, false);
        }
    }
    throw std::runtime_error("Outside Linux shared files");
}
Json handler(const string &name)
{
    check(desktop_id(name), "Invalid desktop ID");
    return load(work / "app-handlers" / name);
}
Args expand(const Json &j, const Args &values)
{
    auto args = list(j, "command"), schemes = list(j, "schemes");
    auto id = get(j, "app");
    check(app_id(id), "Invalid application");
    bool inserted = false;
    for (auto &field : list(j, "arguments")) {
        if (!file_field(field)) {
            args.push_back(field);
            continue;
        }
        check(!inserted && ((field == "%U" || field == "%F") || values.size() <= 1), "Invalid number of files");
        inserted = true;
        for (auto &v : values) {
            auto scheme = take(g_uri_parse_scheme(v.c_str()));
            scheme = take(g_ascii_strdown(scheme.c_str(), -1));
            if (scheme.empty() || scheme == "file")
                args.push_back(local_file(v, id));
            else {
                check((field == "%u" || field == "%U") &&
                          std::find(schemes.begin(), schemes.end(), scheme) != schemes.end() &&
                          v.find_first_of(" \t\r\n") == string::npos &&
                          g_uri_is_valid(v.c_str(), G_URI_FLAGS_NONE, nullptr),
                      "Unregistered URI scheme");
                args.push_back(v);
            }
        }
    }
    check(values.empty() || inserted, "Application takes no files");
    return args;
}
std::vector<char *> raw(Args &a)
{
    std::vector<char *> v;
    for (auto &s : a)
        v.push_back(s.data());
    v.push_back(nullptr);
    return v;
}
[[noreturn]] void execute(Args &a)
{
    check(!a.empty() && fs::path(a[0]).is_absolute(), "Expected absolute executable");
    auto v = raw(a);
    execv(a[0].c_str(), v.data());
    throw std::runtime_error(a[0] + ": " + g_strerror(errno));
}
int status(pid_t child)
{
    int s;
    while (waitpid(child, &s, 0) < 0)
        if (errno != EINTR)
            throw std::runtime_error("Child wait failed");
    return WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s);
}
volatile sig_atomic_t gpu_pid = 0, interrupted = 0;
void forward(int sig)
{
    interrupted = 1;
    if (gpu_pid > 0)
        kill(gpu_pid, sig);
}
int run(const string &app, const fs::path &profile, Args cmd, bool gpu = true)
{
    check(app_id(app) && profile.is_absolute() && !cmd.empty(), "Invalid profile");
    fs::current_path(profile);
    for (auto [key, dir] : std::map<string, string>{{"HOME", "home"},
                                                    {"XDG_DATA_HOME", "share"},
                                                    {"XDG_CONFIG_HOME", "config"},
                                                    {"XDG_CACHE_HOME", "cache"},
                                                    {"FLATPAK_USER_DIR", "flatpak"}})
        check(setenv(key.c_str(), (profile / dir).c_str(), 1) == 0, "Cannot set profile");
    auto mode = desktop_policy(work, profile, app, cmd);
    if (!gpu || !mode.gpu)
        execute(cmd);
    auto selection = select_graphics(work, app, cmd, mode);
    auto &fast = selection.command;
    if (fast.empty())
        execute(cmd);
    if (!mode.chromium && !selection.virgl)
        execute(fast);
    int fds[2];
    check(!pipe2(fds, O_CLOEXEC), "Cannot open graphics log");
    auto start = g_get_monotonic_time();
    bool failed = false;
    pid_t child = fork();
    check(child >= 0, "Cannot launch GPU process");
    if (!child) {
        dup2(fds[1], 2);
        execute(fast);
    }
    close(fds[1]);
    gpu_pid = child;
    for (int sig : {SIGINT, SIGTERM, SIGHUP})
        signal(sig, forward);
    FILE *stream = fdopen(fds[0], "r");
    check(stream, "Cannot read graphics log");
    char line[8192];
    while (fgets(line, sizeof(line), stream)) {
        fputs(line, stderr);
        const auto elapsed = g_get_monotonic_time() - start;
        if ((mode.chromium && strstr(line, "GPU process isn't usable") && elapsed < 45000000) ||
            (selection.virgl && strstr(line, "lost connection to rendering server") && elapsed < 12000000))
            failed = true;
    }
    fclose(stream);
    int code = status(child);
    gpu_pid = 0;
    for (int sig : {SIGINT, SIGTERM, SIGHUP})
        signal(sig, SIG_DFL);
    if (code && failed && !interrupted) {
        g_printerr("FlatpakGraphics app=%s backend=software reason=gpu-startup-error\n", app.c_str());
        execute(cmd);
    }
    return code;
}
void choose(const string &value)
{
    auto path = local_file(value);
    auto type = content_type(path);
    check(gtk_init_check(nullptr, nullptr), "GTK display required");
    auto *dlg = app_dialog(type, path.filename());
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK) {
        Obj<GAppInfo> app(gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(dlg)), g_object_unref);
        check(local_file(value) == path, "File changed during selection");
        launch(app.get(), take(g_filename_to_uri(path.c_str(), nullptr, nullptr)), type, dlg);
    }
    gtk_widget_destroy(dlg);
}
Json activation(const string &app)
{
    check(app_id(app), "Invalid app ID");
    return load(work / "app-activations" / (app + ".json"));
}
void settings()
{
    check(gtk_init_check(nullptr, nullptr), "GTK display required");
    auto *dialog = gtk_dialog_new_with_buttons("Startup Applications", nullptr, GTK_DIALOG_MODAL, "_Cancel",
                                               GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 480, 350);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr), *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_container_add(GTK_CONTAINER(scroll), box);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), scroll, true, true, 0);
    struct Choice {
        string id, profile;
        GtkWidget *widget;
        bool active;
    };
    std::vector<Choice> choices;
    for (auto &p : paths(work / "app-activations")) {
        string id = p.stem();
        if (!app_id(id) || p.extension() != ".json")
            continue;
        auto profile = get(activation(id), "profile");
        auto dest = startup_path(work, id);
        bool active = false;
        if (fs::exists(dest)) {
            auto j = load(dest);
            active = flag(j, "enabled") && get(j, "profile") == profile;
        }
        Obj<GDesktopAppInfo> app(g_desktop_app_info_new((id + ".desktop").c_str()), g_object_unref);
        auto *w =
            gtk_check_button_new_with_label(app ? g_app_info_get_display_name(G_APP_INFO(app.get())) : id.c_str());
        gtk_widget_set_tooltip_text(w, id.c_str());
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), active);
        gtk_box_pack_start(GTK_BOX(box), w, false, false, 0);
        choices.push_back({id, profile, w, active});
    }
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
        for (auto &c : choices) {
            bool enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(c.widget));
            if (enabled == c.active)
                continue;
            auto p = startup_path(work, c.id);
            auto j = fs::exists(p) ? load(p) : record();
            if (!json_object_object_get(j.get(), "profile") || get(j, "profile") != c.profile) {
                j = record();
                put(j, "profile", c.profile);
                put(j, "commandline", Args{});
                boolean(j, "dbus", false);
            }
            boolean(j, "enabled", enabled);
            put(j, "source", "user");
            save(p, j);
        }
    gtk_widget_destroy(dialog);
}
void autostart()
{
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    std::map<pid_t, string> children;
    for (auto &p : paths(work / "permission-data/autostart"))
        try {
            string app = p.stem();
            if (!app_id(app) || p.extension() != ".json")
                continue;
            auto j = load(p);
            if (!flag(j, "enabled"))
                continue;
            auto info = activation(app);
            auto profile = get(info, "profile");
            check(profile == get(j, "profile"), "profile-changed");
            if (get(j, "source") == "portal")
                check(bus && permission_value(bus.get(), "background", "background", app) == "yes",
                      "background-permission");
            if (flag(j, "dbus") && bus) {
                string path = "/" + app;
                std::replace(path.begin(), path.end(), '.', '/');
                std::replace(path.begin(), path.end(), '-', '_');
                GError *err = nullptr;
                auto *r = g_dbus_connection_call_sync(
                    bus.get(), app.c_str(), path.c_str(), "org.freedesktop.Application", "Activate",
                    g_variant_new("(a{sv})", nullptr), nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
                if (r) {
                    g_variant_unref(r);
                    g_print("SessionAutostart app=%s method=dbus\n", app.c_str());
                    continue;
                }
                if (err && err->domain == G_DBUS_ERROR &&
                    (err->code == G_DBUS_ERROR_SERVICE_UNKNOWN || err->code == G_DBUS_ERROR_NAME_HAS_NO_OWNER ||
                     err->code == G_DBUS_ERROR_UNKNOWN_METHOD || err->code == G_DBUS_ERROR_UNKNOWN_OBJECT))
                    g_clear_error(&err);
                success(err);
            }
            auto args = list(j, "commandline"), cmd = list(info, "command");
            if (!args.empty()) {
                validate_cmd(args);
                auto it = std::find(cmd.begin(), cmd.end(), app);
                check(it != cmd.end(), "Invalid startup record");
                cmd.erase(it, cmd.end());
                cmd.erase(
                    std::remove_if(cmd.begin(), cmd.end(), [](auto &s) { return s.find("--command=") == 0; }),
                    cmd.end());
                cmd.push_back("--command=" + args[0]);
                cmd.push_back(app);
                cmd.insert(cmd.end(), args.begin() + 1, args.end());
            } else if (fs::exists(work / "app-handlers" / (app + ".desktop"))) {
                auto h = handler(app + ".desktop");
                if (get(h, "profile") == profile)
                    cmd = expand(h, {});
            }
            Args child = {self,
                          "--work",
                          work,
                          "start-record",
                          app,
                          profile,
                          std::find(args.begin(), args.end(), "--disable-gpu") == args.end() ? "gpu" : "software"};
            child.insert(child.end(), cmd.begin(), cmd.end());
            auto v = raw(child);
            GPid pid;
            GError *err = nullptr;
            g_spawn_async(nullptr, v.data(), nullptr, G_SPAWN_DO_NOT_REAP_CHILD, nullptr, nullptr, &pid, &err);
            success(err);
            children[pid] = app;
            g_print("SessionAutostart app=%s method=flatpak pid=%d\n", app.c_str(), pid);
        } catch (const std::exception &e) {
            g_printerr("SessionAutostartSkipped app=%s reason=%s\n", p.stem().c_str(), e.what());
        }
    g_print("session_autostart_ready=1\n");
    while (!children.empty()) {
        int rc;
        pid_t pid = waitpid(-1, &rc, 0);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        g_print("SessionAutostartExited app=%s status=%d\n", children[pid].c_str(), rc);
        children.erase(pid);
    }
}
int menu_launch(const string &id)
{
    check(desktop_id(id), "Invalid desktop ID");
    auto logs = work / "catalog/run-logs";
    fs::create_directories(logs);
    auto path = logs / (id + ".log");
    Fd fd(open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600));
    auto start = lseek(fd.n, 0, SEEK_END);
    auto pid = fork();
    check(pid >= 0, "Cannot start application");
    if (!pid) {
        dup2(fd.n, 2);
        execl(self.c_str(), self.c_str(), "--work", work.c_str(), "open", id.c_str(), nullptr);
        _exit(127);
    }
    int code = status(pid);
    if (code && gtk_init_check(nullptr, nullptr)) {
        auto *dlg = gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                           "Could not run %s", id.c_str());
        std::ifstream f(path);
        f.seekg(std::max(start, lseek(fd.n, 0, SEEK_END) - 2400));
        string detail((std::istreambuf_iterator<char>(f)), {});
        auto text = take(g_utf8_make_valid(detail.c_str(), detail.size()));
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", text.c_str());
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
    }
    return code;
}
} // namespace
int main(int argc, char **argv)
try {
    using namespace desk;
    setlocale(LC_ALL, "");
    self = fs::absolute(argv[0]);
    if (string(argv[0]).find('/') == string::npos)
        self = take(g_find_program_in_path(argv[0]));
    Args a(argv + 1, argv + argc);
    if (a.size() >= 2 && a[0] == "--work") {
        work = fs::absolute(a[1]).lexically_normal();
        a.erase(a.begin(), a.begin() + 2);
    }
    check(!a.empty(), "Expected desktop subcommand");
    string action = a[0];
    a.erase(a.begin());
    if (action == "handoff-open" && !a.empty() && fs::path(a.front()).is_absolute()) {
        // Report the opener's own exit code. PRoot can keep tracing its
        // descendants long after GIO has finished dispatching the request.
        auto av = raw(a);
        int rc = 0;
        GError *err = nullptr;
        if (!g_spawn_sync(nullptr, av.data(), nullptr, G_SPAWN_STDOUT_TO_DEV_NULL,
                          nullptr, nullptr, nullptr, nullptr, &rc, &err))
            success(err);
        int code = WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + WTERMSIG(rc);
        g_print("open-status=%d\n", code);
        return code;
    } else if (action == "prepare" && a.size() > 1)
        prepare(a[0], Args(a.begin() + 1, a.end()));
    else if (action == "refresh")
        refresh();
    else if (action == "menu")
        menu();
    else if (action == "rule" && a.size() >= 3)
        write_record(a[0], a[1], "", Args(a.begin() + 2, a.end()));
    else if (action == "register") {
        bool only = !a.empty() && a[0] == "--activation-only";
        if (only)
            a.erase(a.begin());
        check(a.size() >= 5, "Expected WORK INSTALLATION APP PROFILE COMMAND...");
        work = fs::absolute(a[0]);
        Lock lock(work / "catalog");
        Args cmd(a.begin() + 4, a.end());
        write_record(work / "app-activations", a[2], a[3], cmd);
        if (!only) {
            publish(work, a[1], a[2], a[3], cmd, false);
            index_mime(work);
        }
    } else if (action == "open" && !a.empty()) {
        auto h = handler(a[0]);
        return run(get(h, "app"), get(h, "profile"), expand(h, Args(a.begin() + 1, a.end())));
    } else if (action == "menu-launch" && a.size() == 1)
        return menu_launch(a[0]);
    else if (action == "choose" && a.size() == 1)
        choose(a[0]);
    else if (action == "startup-settings")
        settings();
    else if (action == "session-autostart")
        autostart();
    else if (action == "start-record" && a.size() >= 4)
        return run(a[0], a[1], Args(a.begin() + 3, a.end()), a[2] == "gpu");
    else if ((action == "launch" || action == "activate") && a.size() == 1) {
        auto j = activation(a[0]);
        return run(a[0], get(j, "profile"), list(j, "command"));
    } else if (action == "dynamic" && a.size() == 1 && desktop_id(a[0])) {
        auto k = keyfile(work / "permission-data/dynamic/applications" / a[0]);
        auto id = field(k, "X-FPC-Application");
        check(app_id(id) && a[0].find(id + ".") == 0, "Invalid dynamic launcher");
        auto h = handler(id + ".desktop");
        check(get(h, "app") == id, "Wrong application");
        auto cmd = list(h, "command"), args = list(parse(field(k, "X-FPC-Arguments")));
        cmd.insert(cmd.end(), args.begin(), args.end());
        return run(id, get(h, "profile"), cmd);
    } else
        throw std::runtime_error("Invalid desktop command or arguments");
    return 0;
} catch (const std::exception &e) {
    g_printerr("flatpak-compat-desktop: %s\n", e.what());
    return 1;
}
