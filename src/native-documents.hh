#pragma once
#include "native-desktop.hh"
#include <gio/gunixfdlist.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <map>
#include <optional>
#include <functional>

namespace desk
{
struct Fd {
    int n = -1;
    explicit Fd(int fd) : n(fd) { check(fd >= 0, "Cannot access file descriptor"); }
    ~Fd()
    {
        if (n >= 0)
            close(n);
    }
    Fd(Fd &&other) noexcept : n(other.n) { other.n = -1; }
    Fd(const Fd &) = delete;
};
inline fs::path descriptor_path(int fd) { return fs::path("/proc/self/fd") / std::to_string(fd); }
inline fs::path identity(GDBusConnection *bus, const fs::path &dir, const char *sender)
{
    if (dir.empty())
        return {};
    std::unique_ptr<GVariant, decltype(&g_variant_unref)> pid(
        g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                    "GetConnectionUnixProcessID", g_variant_new("(s)", sender),
                                    G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
        g_variant_unref);
    if (!pid)
        return {};
    guint number;
    g_variant_get(pid.get(), "(u)", &number);
    auto name = std::to_string(number);
    std::ifstream stat("/proc/" + name + "/stat");
    string line, stamp;
    std::getline(stat, line);
    auto pos = line.rfind(") ");
    if (pos == string::npos)
        return {};
    std::istringstream fields(line.substr(pos + 2));
    for (int i = 3; i <= 22; i++)
        if (!(fields >> stamp))
            return {};
    return dir / (name + "." + stamp);
}
inline string application(const fs::path &path)
{
    string id;
    std::ifstream(path) >> id;
    return app_id(id) ? id : "";
}
inline fs::path copies(const fs::path &work, const string &app)
{
    check(app_id(app), "Expected a registered Flatpak recipient");
    auto root = work / "document-copies" / app;
    check(fs::is_directory(root) && !fs::is_symlink(root) && !fs::is_symlink(root.parent_path()),
          "No document directory for " + app);
    return root;
}
inline fs::path slot(const fs::path &dir, const fs::path &name)
{
    check(!name.empty() && name == name.filename() && name != "." && name != "..", "Invalid file name");
    string pattern = dir / "export-XXXXXX";
    check(g_mkdtemp(pattern.data()), "Cannot create document slot");
    return fs::path(pattern) / name;
}
inline void copy_fd(int in, int out)
{
    struct stat st {
    };
    check(!fstat(in, &st) && S_ISREG(st.st_mode), "Expected regular document");
    char buf[65536];
    off_t pos = 0;
    for (;;) {
        ssize_t n = pread(in, buf, sizeof(buf), pos);
        if (n < 0 && errno == EINTR)
            continue;
        check(n >= 0, "Cannot read document");
        if (!n)
            break;
        for (ssize_t i = 0; i < n;) {
            ssize_t w = write(out, buf + i, n - i);
            if (w < 0 && errno == EINTR)
                continue;
            check(w > 0, "Cannot write document");
            i += w;
        }
        pos += n;
    }
    check(!fsync(out), "Cannot flush document");
}
inline fs::path receive(const fs::path &dir, int fd, const fs::path &name, bool writable = false,
                        const string &id = {})
{
    fs::path dest;
    if (id.empty())
        dest = slot(dir, name);
    else {
        check(g_uuid_string_is_valid(id.c_str()) && !name.empty() && name == name.filename() && name != "." &&
                  name != ".." && !mkdir((dir / id).c_str(), 0700),
              "Invalid or occupied document slot");
        dest = dir / id / name;
    }
    try {
        Fd out(open(dest.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, writable ? 0600 : 0400));
        if (fd >= 0) {
            int flags = fcntl(fd, F_GETFL);
            check(flags >= 0 && (flags & O_ACCMODE) != O_WRONLY, "Expected readable file");
            if (flags & O_PATH) {
                Fd read(open(descriptor_path(fd).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
                copy_fd(read.n, out.n);
            } else
                copy_fd(fd, out.n);
        }
        return dest;
    } catch (...) {
        fs::remove(dest);
        fs::remove(dest.parent_path());
        throw;
    }
}
struct Shared {
    Fd fd;
    fs::path path, root;
    Shared(GDBusMethodInvocation *call, int index, const fs::path &dir, const fs::path &source,
           bool writable = false)
        : fd(extract(call, index)), root(dir)
    {
        struct stat st {
        };
        if (fstat(fd.n, &st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))
            throw std::invalid_argument("Regular file or directory required");
        int mode = fcntl(fd.n, F_GETFL);
        check(!writable || (mode >= 0 && (mode & O_ACCMODE) == O_RDWR),
              "Writable transfer requires read/write access");
        auto target = fs::read_symlink(descriptor_path(fd.n)).lexically_normal();
        for (auto &base : {dir, source})
            if (within(target, base)) {
                path = fs::canonical(dir / target.lexically_relative(base));
                verify();
                break;
            }
        if (path.empty())
            check(S_ISREG(st.st_mode) && !writable, "File outside shared directory");
    }
    static int extract(GDBusMethodInvocation *call, int index)
    {
        auto *list = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(call));
        if (!list || index < 0 || index >= g_unix_fd_list_get_length(list))
            throw std::invalid_argument("Invalid descriptor index");
        return g_unix_fd_list_get(list, index, nullptr);
    }
    void verify() const
    {
        struct stat a {
        }, b{};
        check(!path.empty() && within(fs::canonical(path), root) && !fstat(fd.n, &a) && !stat(path.c_str(), &b) &&
                  a.st_dev == b.st_dev && a.st_ino == b.st_ino,
              "Shared path does not match its descriptor");
    }
};
struct Stamp {
    struct stat st {
    };
    bool operator==(const Stamp &b) const
    {
        return st.st_dev == b.st.st_dev && st.st_ino == b.st.st_ino && st.st_size == b.st.st_size &&
               st.st_mtim.tv_sec == b.st.st_mtim.tv_sec && st.st_mtim.tv_nsec == b.st.st_mtim.tv_nsec &&
               st.st_ctim.tv_sec == b.st.st_ctim.tv_sec && st.st_ctim.tv_nsec == b.st.st_ctim.tv_nsec;
    }
};
inline std::optional<Stamp> stamp(const fs::path &p)
{
    Stamp s;
    if (lstat(p.c_str(), &s.st) < 0 && errno == ENOENT)
        return {};
    check(S_ISREG(s.st.st_mode), "Document must be a regular file");
    return s;
}
struct Draft {
    fs::path original, copy, root;
    std::optional<Stamp> before, last;
    Obj<GFileMonitor> watcher{nullptr, g_object_unref};
    guint timer = 0;
    std::function<void(const std::optional<Stamp> &)> saved;
    bool cancelled = false;
    void flush() noexcept
    {
        fs::path tmp;
        try {
            if (cancelled)
                return;
            if (fs::is_symlink(copy.parent_path()) || fs::is_symlink(copy.parent_path().parent_path()) ||
                fs::is_symlink(copy.parent_path().parent_path().parent_path()))
                return;
            auto current = stamp(copy);
            if (!current || current == last)
                return;
            check(fs::canonical(original.parent_path()) == original.parent_path() && within(original, root) &&
                      stamp(original) == before,
                  "Original changed outside the application");
            Fd in(open(copy.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
            string pattern = original.parent_path() / ".flatpak-save-XXXXXX";
            Fd out(g_mkstemp_full(pattern.data(), O_CLOEXEC | O_RDWR, 0600));
            tmp = pattern;
            copy_fd(in.n, out.n);
            if (before)
                check(!fchmod(out.n, before->st.st_mode & 0777), "Cannot preserve file mode");
            check(stamp(original) == before && stamp(copy) == current, "Document changed during writeback");
            fs::rename(tmp, original);
            tmp.clear();
            before = stamp(original);
            last = current;
            if (saved)
                saved(before);
            g_print("DocumentWriteback file=%s\n", original.filename().c_str());
        } catch (const std::exception &error) {
            std::error_code ec;
            if (!tmp.empty())
                fs::remove(tmp, ec);
            try {
                auto dir = root / "Recovered Flatpak files";
                fs::create_directories(dir);
                check(within(fs::canonical(dir), root), "Invalid recovery directory");
                Fd in(open(copy.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
                auto saved = receive(dir, in.n, copy.filename(), true);
                last = stamp(copy);
                g_printerr("DocumentWritebackConflict recovered=%s reason=%s\n", saved.c_str(), error.what());
            } catch (const std::exception &e) {
                g_printerr("DocumentWritebackFailed copy=%s reason=%s\n", copy.c_str(), e.what());
            }
        }
    }
    void watch()
    {
        Obj<GFile> dir(g_file_new_for_path(copy.parent_path().c_str()), g_object_unref);
        GError *e = nullptr;
        watcher.reset(g_file_monitor_directory(dir.get(), G_FILE_MONITOR_WATCH_MOVES, nullptr, &e));
        success(e);
        g_signal_connect(watcher.get(), "changed",
                         G_CALLBACK(+[](GFileMonitor *, GFile *f, GFile *other, GFileMonitorEvent, gpointer data) {
                             auto *d = static_cast<Draft *>(data);
                             if (d->copy != take(g_file_get_path(f)) &&
                                 (!other || d->copy != take(g_file_get_path(other))))
                                 return;
                             if (d->timer)
                                 g_source_remove(d->timer);
                             d->timer = g_timeout_add(
                                 275,
                                 +[](gpointer p) -> gboolean {
                                     auto *d = static_cast<Draft *>(p);
                                     d->timer = 0;
                                     d->flush();
                                     return G_SOURCE_REMOVE;
                                 },
                                 d);
                         }),
                         this);
    }
    void cancel()
    {
        cancelled = true;
        if (timer)
            g_source_remove(timer);
        timer = 0;
        if (watcher) {
            g_signal_handlers_disconnect_by_data(watcher.get(), this);
            g_file_monitor_cancel(watcher.get());
            watcher.reset();
        }
    }
    ~Draft()
    {
        if (watcher)
            flush();
        cancel();
    }
};
struct Documents {
    fs::path work, root;
    struct Grant {
        string app;
        fs::path original, copy;
        bool writable, persistent;
        std::optional<Stamp> source;
    };
    std::map<string, Grant> grants;
    std::map<string, string> skipped;
    std::map<fs::path, Draft> drafts;
    // Persist metadata only. Each new desktop recreates a fresh copy in its
    // private, per-app view. Never follow a new source symlink after consent.
    fs::path records() const
    {
        auto dir = work / "permission-data/document-grants";
        fs::create_directories(dir);
        check(!fs::is_symlink(dir) && fs::is_directory(dir), "Invalid document grant directory");
        return dir;
    }
    static string revision(const Stamp &s)
    {
        const auto &st = s.st;
        return std::to_string(st.st_dev) + "/" + std::to_string(st.st_ino) + "/" +
               std::to_string(st.st_ctim.tv_sec) + "/" + std::to_string(st.st_ctim.tv_nsec);
    }
    void remember(const string &id, const std::optional<Stamp> &before)
    {
        if (!before)
            return; // SaveFile: a new name is not authorized until it has actually been written.
        auto &g = grants.at(id);
        auto j = record();
        put(j, "app", g.app);
        put(j, "file", g.original.lexically_relative(root).string());
        put(j, "revision", revision(*before));
        boolean(j, "write", g.writable);
        save(records() / id, j);
    }
    fs::path export_file(const string &app, const fs::path &p, bool writable, bool create, bool persist = false,
                         const string &restored = {}, const string &expected = {})
    {
        check(!root.empty() && within(p, root) && p == p.lexically_normal() &&
                  fs::canonical(p.parent_path()) == p.parent_path(),
              "Outside desktop files");
        auto dir = copies(work, app);
        auto before = stamp(p);
        check(before || create, "Missing document");
        if (restored.empty())
            for (auto &[id, g] : grants)
                if (g.original == p && g.app == app && g.writable == writable && g.source == before &&
                    !fs::is_symlink(g.copy.parent_path()) && stamp(g.copy)) {
                    if (persist && !g.persistent) {
                        remember(id, before);
                        g.persistent = true;
                    }
                    return g.copy;
                }
        check(restored.empty() || (before && revision(*before) == expected), "Stale document grant");
        auto id = restored.empty() ? take(g_uuid_string_random()) : restored;
        check(!grants.count(id), "Duplicate document ID");
        fs::path copy;
        if (before) {
            Fd file(open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            copy = receive(dir, file.n, p.filename(), writable, id);
        } else
            copy = receive(dir, -1, p.filename(), true, id);
        try {
            check(stamp(p) == before, "Source changed while copying");
            grants.emplace(id, Grant{app, p, copy, writable, persist, before});
            if (writable) {
                auto &draft = drafts[copy];
                draft.original = p;
                draft.copy = copy;
                draft.root = root;
                draft.before = before;
                draft.last = stamp(copy);
                draft.saved = [this, id](const std::optional<Stamp> &revision) {
                    auto &g = grants.at(id);
                    g.source = revision;
                    if (g.persistent)
                        remember(id, g.source);
                };
                draft.watch();
            }
            if (persist && restored.empty())
                remember(id, before);
            return copy;
        } catch (...) {
            if (drafts.count(copy))
                drafts.at(copy).cancel();
            drafts.erase(copy);
            grants.erase(id);
            fs::remove(copy);
            fs::remove(copy.parent_path());
            throw;
        }
    }
    void restore()
    {
        auto dir = records();
        for (const auto &file : fs::directory_iterator(dir)) {
            string id = file.path().filename();
            if (!g_uuid_string_is_valid(id.c_str()) || file.is_symlink() || !file.is_regular_file())
                continue;
            try {
                auto j = load(file.path());
                auto app = get(j, "app");
                check(app_id(app), "Invalid recipient");
                skipped[id] = app;
                fs::path rel = get(j, "file");
                check(!rel.empty() && rel.is_relative() && rel == rel.lexically_normal() && *rel.begin() != "..",
                      "Invalid document path");
                auto *write = json_object_object_get(j.get(), "write");
                check(json_object_is_type(write, json_type_boolean), "Invalid permission");
                export_file(app, root / rel, json_object_get_boolean(write), false, true, id, get(j, "revision"));
                skipped.erase(id);
            } catch (const std::exception &e) {
                g_printerr("DocumentGrantSkipped id=%s reason=%s\n", id.c_str(), e.what());
            }
        }
    }
    Args remembered(const string &app) const
    {
        Args ids;
        for (const auto &[id, g] : grants)
            if (g.persistent && g.app == app)
                ids.push_back(id);
        for (const auto &[id, owner] : skipped)
            if (app == owner)
                ids.push_back(id);
        return ids;
    }
    void revoke(const string &app, const string &id, bool keep_read = false)
    {
        if (auto failed = skipped.find(id); failed != skipped.end() && failed->second == app && !keep_read) {
            fs::remove(records() / id);
            skipped.erase(failed);
            return;
        }
        auto it = grants.find(id);
        check(it != grants.end() && it->second.app == app, "No matching document grant");
        auto &g = it->second;
        if (keep_read && !g.writable)
            return;
        if (g.persistent)
            fs::remove(records() / id);
        if (auto draft = drafts.find(g.copy); draft != drafts.end()) {
            draft->second.cancel(); // Do not flush an old queued edit after the user revokes.
            drafts.erase(draft);
        }
        g.writable = false;
        auto dir = copies(work, app);
        Fd slotfd(open((dir / id).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (keep_read) {
            Fd f(openat(slotfd.n, g.copy.filename().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            struct stat st {
            };
            check(!fstat(f.n, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 && !fchmod(f.n, 0400),
                  "Invalid document copy");
            if (g.persistent)
                remember(id, g.source);
        } else {
            check(!unlinkat(slotfd.n, g.copy.filename().c_str(), 0) || errno == ENOENT,
                  "Cannot remove document copy");
            rmdir((dir / id).c_str()); // Leave unrelated app files alone.
            grants.erase(it);
        }
    }
    ~Documents()
    {
        // Complete pending writeback while every grant and draft is still addressable.
        for (auto &[copy, draft] : drafts) {
            draft.flush();
            draft.cancel();
        }
    }
};
} // namespace desk
