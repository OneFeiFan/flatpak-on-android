#pragma once
#include "native-process.hh"
#include <sys/socket.h>
#include <sys/un.h>

namespace launch
{
inline string local_display(string value)
{
    if (value.rfind("unix:", 0) == 0)
        value.erase(0, 4);
    if (value.rfind("unix/:", 0) == 0)
        value.erase(0, 5);
    auto dot = value.find('.');
    auto decimal = [](const string &n) {
        return !n.empty() && n.size() <= 5 && n.find_first_not_of("0123456789") == string::npos &&
               std::stoul(n) <= 65535;
    };
    check(!value.empty() && value.front() == ':' && decimal(value.substr(1, dot - 1)) &&
              (dot == string::npos || decimal(value.substr(dot + 1))),
          "prepared chroot needs a local DISPLAY, e.g. :0 or :1.0");
    return value;
}
inline Path x_socket(const string &display)
{
    const auto value = local_display(display);
    return "/tmp/.X11-unix/X" + std::to_string(std::stoul(value.substr(1)));
}
inline string bus_config(const Path &work, const string &kind)
{
    string socket = (work / "run" / (kind + "-bus")).string();
    check(socket.find_first_of("<>&'\"") == string::npos, "invalid D-Bus address");
    return "<busconfig><type>" + kind + "</type><listen>unix:path=" + socket +
           "</listen><auth>EXTERNAL</auth><policy context=\"default\"><allow user=\"*\"/><allow "
           "send_destination=\"*\"/><allow receive_sender=\"*\"/><allow own=\"*\"/></policy></busconfig>";
}
inline bool file_matches(const Path &file, const string &expected)
{
    struct stat st {};
    return !lstat(file.c_str(), &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() && st.st_nlink == 1 &&
           !(st.st_mode & 077) && st.st_size == off_t(expected.size()) && read(file) == expected;
}

// /work is fixed inside a prepared desktop. Lock the directory itself, since
// another launcher can specify a different state directory for the same root.
struct PreparedWork {
    int fd = -1;
    Path dir;
    string identity;
    PreparedWork() = default;
    PreparedWork(const PreparedWork &) = delete;
    ~PreparedWork() { if (fd >= 0) close(fd); }

    static const std::set<string> &managed()
    {
        static const std::set<string> names = {
            "config", "permission-data", "linux-files", "desktop-files", "installed", "calculator",
            "kate", "vscode", "chromium", "flatseal", "broker", "run", "share", "tmp", "x11-tmp",
            "cache", "home", "flatpak", "proot-tmp", "document-copies", "catalog", "app-handlers",
            "app-activations", "system.conf", "session.conf", "gpu", "qt-tmpfile-compat.so",
            "glycin-compat", "dunstrc"};
        return names;
    }
    static bool inactive(const Path &path)
    {
        struct stat st {};
        if (lstat(path.c_str(), &st))
            return errno == ENOENT;
        sockaddr_un address{};
        if (!S_ISSOCK(st.st_mode) || path.string().size() >= sizeof(address.sun_path))
            return false;
        address.sun_family = AF_UNIX;
        strcpy(address.sun_path, path.c_str());
        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (s < 0)
            return false;
        bool stale = connect(s, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 &&
                     (errno == ECONNREFUSED || errno == ENOENT);
        close(s);
        return stale;
    }
    void clean()
    {
        // Never follow a profile link into persistent data. Leave the marker
        // until the last removal so an interrupted cleanup can be retried.
        check(file_matches(dir / ".fpc-session", identity), "unexpected /work session marker");
        for (const auto &name : managed())
            fs::remove_all(dir / name);
        fs::remove(dir / ".fpc-session");
    }
    void acquire(const Path &work, const Path &state, bool inspect = false)
    {
        dir = work;
        fd = open(dir.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
        struct stat st {};
        check(fd >= 0 && !fstat(fd, &st) && st.st_uid == getuid() && (st.st_mode & 0777) == 0700,
              "provide a real /work directory owned by the app UID with mode 0700");
        check(!flock(fd, LOCK_EX | LOCK_NB), "/work is busy; stop the previous desktop first");
        identity = "flatpak-compat-work-v1\n" + std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino) +
                   "\n" + state.string() + "\n";
        const bool marked = file_matches(dir / ".fpc-session", identity);
        for (const auto &entry : fs::directory_iterator(dir)) {
            string name = entry.path().filename();
            // v0.1.1 left just these exact two generated files on normal exit.
            bool known = marked ? name == ".fpc-session" || managed().count(name)
                                : (name == "system.conf" || name == "session.conf") &&
                                      file_matches(entry.path(), bus_config(dir, name.substr(0, name.find('.'))));
            check(known, "unrecognized /work content: " + name + "; provide a separate empty /work");
        }
        if (marked) {
            for (auto name : {"run", "broker"}) {
                auto type = fs::symlink_status(dir / name).type();
                check(type == fs::file_type::not_found || type == fs::file_type::directory, "invalid /work service directory");
            }
            for (auto name : {"run/session-bus", "run/system-bus", "broker/broker.sock"})
                check(inactive(dir / name), "previous desktop service still active; retry after shutdown");
        }
        if (inspect)
            return;
        if (marked)
            clean();
        else
            for (auto name : {"system.conf", "session.conf"})
                fs::remove(dir / name);
        check(fs::is_empty(dir), "/work changed during preparation");
        write(dir / ".fpc-session", identity);
    }
};

// An opener exits after handing off to GIO. Killing all tracees at that
// point also kills the new handler before it can connect to the desktop.
inline bool opener(const Args &command)
{
    if (command.empty())
        return false;
    auto name = Path(command.front()).filename();
    return name == "xdg-open" || (command.size() >= 2 &&
           ((name == "gio" && command[1] == "open") ||
            (name == "flatpak-compat-desktop" && command[1] == "choose")));
}
} // namespace launch
