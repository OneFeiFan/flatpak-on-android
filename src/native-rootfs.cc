#include "native-rootfs.hh"
#include "native-gpu-stage.hh"

#include <algorithm>
#include <cerrno>
#include <deque>
#include <sstream>
#include <stdexcept>

#include <fcntl.h>
#include <pty.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace fpc {

std::string guest_path(std::string_view value)
{
    if (value.empty() || value.front() != '/' || value.find('\0') != std::string_view::npos)
        throw std::runtime_error("PATH_DENIED: expected an absolute path");
    std::istringstream parts{std::string(value)};
    std::string result, part;
    while (std::getline(parts, part, '/')) {
        if (part == "..")
            throw std::runtime_error("PATH_DENIED: " + std::string(value));
        if (!part.empty() && part != ".")
            result += "/" + part;
    }
    return result.empty() ? "/" : result;
}

bool covers(std::string_view path, std::string_view prefix)
{
    return prefix == "/" || path == prefix ||
           (path.size() > prefix.size() && path.substr(0, prefix.size()) == prefix &&
            path[prefix.size()] == '/');
}
bool bind_kind(std::string_view kind)
{
    return one_of(kind, {"bind", "bind-try", "ro-bind", "ro-bind-try", "dev-bind", "dev-bind-try"});
}
bool fd_bind_kind(std::string_view kind) { return one_of(kind, {"bind-fd", "ro-bind-fd"}); }
bool payload_kind(std::string_view kind) { return one_of(kind, {"file", "bind-data", "ro-bind-data"}); }
bool directory_kind(std::string_view kind) { return one_of(kind, {"dir", "tmpfs", "proc", "dev", "remount-ro"}); }

bool app_id(std::string_view value)
{
    unsigned parts = 0;
    bool empty = true;
    for (const char ch : value) {
        if (ch == '.') {
            if (empty)
                return false;
            ++parts;
            empty = true;
        } else {
            if (!(ch >= 'A' && ch <= 'Z') && !(ch >= 'a' && ch <= 'z') &&
                !(ch >= '0' && ch <= '9') && ch != '_' && ch != '-')
                return false;
            empty = false;
        }
    }
    return !empty && parts >= 2;
}

bool missing_path(const fs::filesystem_error &error)
{
    return error.code() == std::errc::no_such_file_or_directory;
}

void make_directory(const fs::path &path, mode_t mode)
{
    if (mkdir(path.c_str(), mode) < 0)
        system_error("mkdir");
}

static std::string template_path(const fs::path &parent, std::string_view prefix)
{
    return (parent / (std::string(prefix) + "XXXXXX")).string();
}
TempFile temp_file(const fs::path &directory, std::string_view prefix)
{
    auto name = template_path(directory, prefix);
    auto fd = checked_fd(mkostemp(name.data(), O_CLOEXEC), "mkostemp");
    return {std::move(name), std::move(fd)};
}
Fd anonymous_file(const fs::path &directory)
{
    auto file = temp_file(directory, ".fd-");
    if (unlink(file.name.c_str()) < 0)
        system_error("unlink temporary file");
    return std::move(file.fd);
}
static fs::path temp_dir(const fs::path &parent, std::string_view prefix)
{
    auto name = template_path(parent, prefix);
    if (!mkdtemp(name.data()))
        system_error("mkdtemp");
    return name;
}
TempDir::TempDir(const fs::path &parent, std::string_view prefix) : path(temp_dir(parent, prefix)) {}

static void discard(const fs::path &path, std::error_code &error)
{
    if (fs::symlink_status(path, error).type() == fs::file_type::directory) {
        fs::permissions(path, fs::perms::owner_all, fs::perm_options::add, error);
        for (fs::directory_iterator iter(path, error), end; iter != end && !error; iter.increment(error)) {
            std::error_code child_error;
            discard(iter->path(), child_error);
        }
    }
    fs::remove(path, error);
}

TempDir::~TempDir()
{
    std::error_code error;
    fs::remove_all(path, error);
    if (error)
        discard(path, error);
}

static std::pair<fs::path, fs::path> host_pty_paths()
{
    const auto master_path = fs::canonical("/dev/ptmx");
    const auto slave_dir = fs::canonical("/dev/pts");
    struct stat attrs {};
    if (stat(master_path.c_str(), &attrs) < 0)
        system_error("stat /dev/ptmx");
    if (!S_ISCHR(attrs.st_mode) || attrs.st_rdev != makedev(5, 2))
        throw std::runtime_error("/dev/ptmx is not the host PTY allocator");
    int master, slave;
    if (openpty(&master, &slave, nullptr, nullptr, nullptr) < 0)
        system_error("openpty");
    auto master_fd = Fd(master);
    auto slave_fd = Fd(slave);
    char tty[4096];
    if (ttyname_r(slave, tty, sizeof(tty)) || fs::canonical(tty).parent_path() != slave_dir)
        throw std::runtime_error("the host PTY slave is not in /dev/pts");
    return {master_path, slave_dir};
}

Sources::Sources(const std::vector<fs::path> &allow,
                 const std::vector<std::pair<std::string, fs::path>> &mappings,
                 const std::vector<fs::path> &installations, bool host_pty, const fs::path &gpu)
{
    for (const auto &path : allow)
        allow_.push_back(fs::canonical(path));
    for (const auto &[guest, host] : mappings)
        mappings_.emplace_back(guest_path(guest), fs::canonical(host));
    std::stable_sort(mappings_.begin(), mappings_.end(),
                     [](const auto &left, const auto &right) { return left.first.size() > right.first.size(); });
    for (const auto &path : installations)
        installations_.push_back(check(path));
    if (!gpu.empty()) {
        android_gpu = check(gpu);
        for (const auto &[path, access] : {std::pair{"/dev/kgsl-3d0", O_RDWR},
                                          std::pair{"/dev/dma_heap/system", O_RDONLY}}) {
            const Fd fd(open(path, access | O_CLOEXEC));
            struct stat attrs {};
            if (!fd || fstat(fd.get(), &attrs) < 0 || !S_ISCHR(attrs.st_mode)) {
                gpu_devices.clear();
                break;
            }
            gpu_devices.emplace_back(path);
        }
    }
    if (host_pty) {
        try {
            pty_paths = host_pty_paths();
        } catch (const std::exception &error) {
            pty_error = error.what();
        }
    }
}

fs::path Sources::check(const fs::path &source) const
{
    const auto real = fs::canonical(source);
    if (std::none_of(allow_.begin(), allow_.end(), [&](const auto &root) {
            return covers(real.native(), root.native());
        }))
        throw std::runtime_error("PATH_DENIED: bind source outside allowed roots: " + source.string());
    return real;
}

fs::path Sources::named(std::string_view value) const
{
    const auto source = guest_path(value);
    for (const auto &[prefix, host] : mappings_) {
        if (covers(source, prefix)) {
            auto rest = std::string_view(source).substr(prefix.size());
            if (!rest.empty() && rest.front() == '/')
                rest.remove_prefix(1);
            return check(rest.empty() ? host : host / rest);
        }
    }
    return check(source);
}

fs::path Sources::opened(int fd) const
{
    const auto path = fs::read_symlink("/proc/self/fd/" + std::to_string(fd));
    fs::path source;
    try {
        source = check(path);
    } catch (const fs::filesystem_error &error) {
        if (!missing_path(error))
            throw;
        source = named(path.native());
    }
    struct stat original {}, reopened {};
    if (fstat(fd, &original) || stat(source.c_str(), &reopened))
        system_error("stat bind descriptor");
    if (original.st_dev != reopened.st_dev || original.st_ino != reopened.st_ino)
        throw std::runtime_error("FD_INVALID: bind source no longer identifies the open object");
    return source;
}

static void materialize_link(const fs::path &path, const fs::path &objects)
{
    if (!fs::is_symlink(path))
        return;
    const auto link = fs::read_symlink(path);
    if (!link.is_absolute() || link.filename().string().rfind(".l2s.", 0) != 0)
        return;
    const auto target = fs::canonical(link);
    if (!covers(target.native(), objects.native()) || !fs::is_regular_file(target))
        throw std::runtime_error("PATH_DENIED: link2symlink target outside the object store: " + path.string());
    auto file = temp_file(path.parent_path(), ".materialize-");
    try {
        fs::copy_file(target, file.name, fs::copy_options::overwrite_existing);
        fs::permissions(file.name, fs::status(target).permissions());
        fs::last_write_time(file.name, fs::last_write_time(target));
        fs::rename(file.name, path);
    } catch (...) {
        std::error_code ignore;
        fs::remove(file.name, ignore);
        throw;
    }
}

static void materialize_tree(const fs::path &path, const fs::path &objects)
{
    if (fs::is_directory(path)) {
        for (const auto &item : fs::recursive_directory_iterator(path))
            materialize_link(item.path(), objects);
    }
}

void Sources::prepare_checkout(const fs::path &source, const std::string &dest) const
{
    const bool application = dest == "/app" || dest == "/usr";
    if (!application && source.filename() != "app")
        return;
    const auto installation = std::find_if(installations_.begin(), installations_.end(), [&](const auto &base) {
        return covers(source.native(), base.native());
    });
    if (installation == installations_.end())
        return;
    const auto relative = source.lexically_relative(*installation);
    const bool catalog = relative == "app";
    const bool payload = application && std::distance(relative.begin(), relative.end()) == 6 &&
                         (*relative.begin() == "app" || *relative.begin() == "runtime") &&
                         relative.filename() == "files";
    if (!catalog && !payload)
        return;
    const auto objects = check(*installation / "repo/objects");
    const std::lock_guard<std::mutex> guard(materialize_mutex_);
    if (payload) {
        materialize_tree(source, objects);
        return;
    }
    for (const auto &app : fs::directory_iterator(source)) {
        const auto active = app.path() / "current/active";
        if (!fs::is_directory(active))
            continue;
        const auto checkout = fs::canonical(active);
        if (covers(checkout.native(), source.native())) {
            materialize_link(checkout / "metadata", objects);
            materialize_tree(checkout / "export", objects);
        }
    }
}

RootFS::RootFS(const fs::path &base, bool mounts)
    : directory(base), real_mounts(mounts), root(base / "root")
{
    make_directory(root, 0700);
}

std::pair<fs::path, bool> RootFS::lookup(std::string_view guest) const
{
    const Binding *nearest = nullptr;
    for (const auto &bind : binds) {
        if (covers(guest, bind.dest) && (!nearest || bind.dest.size() > nearest->dest.size()))
            nearest = &bind;
    }
    if (!nearest)
        return {guest == "/" ? root : root / guest.substr(1), private_root_};
    const auto prefix = nearest->dest.size();
    return {guest.size() == prefix ? nearest->source : nearest->source / guest.substr(prefix + 1),
            nearest->private_source};
}

static std::deque<std::string> components(std::string_view path)
{
    std::istringstream parts{std::string(path)};
    std::deque<std::string> result;
    std::string part;
    while (std::getline(parts, part, '/'))
        result.push_back(part);
    return result;
}

fs::path RootFS::real_guest_path(const std::string &guest) const
{
    auto pending = components(guest);
    fs::path current("/");
    unsigned links = 0;
    while (!pending.empty()) {
        const auto part = std::move(pending.front());
        pending.pop_front();
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            current = current.parent_path();
            continue;
        }
        const auto child = current / part;
        const auto backing = lookup(child.native()).first;
        if (!fs::is_symlink(backing)) {
            current = child;
            continue;
        }
        if (++links > 40)
            throw std::runtime_error("PATH_DENIED: guest symlink loop");
        const auto target = fs::read_symlink(backing);
        if (target.is_absolute())
            current = "/";
        const auto segments = components(target.native());
        pending.insert(pending.begin(), segments.begin(), segments.end());
    }
    return lookup(current.native()).first;
}

void RootFS::parents(const std::string &dest, mode_t mode)
{
    fs::path current("/");
    const auto components = fs::path(dest).parent_path().relative_path();
    for (const auto &part : components) {
        if (part.empty())
            continue;
        current /= part;
        const auto [path, private_source] = lookup(current.native());
        if (fs::is_symlink(path) || (fs::exists(path) && !fs::is_directory(path)))
            throw std::runtime_error("PATH_DENIED: invalid destination parent " + current.string());
        if (!fs::exists(path)) {
            if (private_source)
                make_directory(path, mode);
            else
                mount(current.native(), stage_dir(mode), true);
        }
    }
}

fs::path RootFS::stage_dir(mode_t mode) const
{
    const auto path = temp_dir(directory, "dir-");
    if (chmod(path.c_str(), mode) < 0)
        system_error("chmod staged directory");
    return path;
}

void RootFS::mount(const std::string &dest, const fs::path &source, bool private_source, bool readonly)
{
    if (dest == "/" || (!real_mounts && (dest.find(':') != std::string::npos ||
        source.native().find(':') != std::string::npos || dest.back() == '!')))
        throw std::runtime_error("PATH_DENIED: backend cannot represent bind destination " + dest);
    binds.erase(std::remove_if(binds.begin(), binds.end(), [&](const auto &item) { return covers(item.dest, dest); }), binds.end());
    binds.push_back({dest, source, private_source});
    for (auto *paths : {&read_only, &remount_read_only}) {
        for (auto iter = paths->begin(); iter != paths->end();) {
            if (covers(*iter, dest))
                iter = paths->erase(iter);
            else
                ++iter;
        }
    }
    if (readonly) {
        read_only.insert(dest);
        if (!real_mounts)
            degraded.insert("read-only bind unavailable");
    }
}

void RootFS::apply(json_object *op, const std::vector<Fd> &fds, const Sources &sources)
{
    const auto kind = bytes(get(op, "op"));
    const auto dest = guest_path(bytes(get(op, "dest")));
    if (kind == "chmod") {
        // Never chmod a host bind, link, or external path. Only modify
        // one of this request's own staged files or directories.
        const auto [path, owned] = lookup(dest);
        const auto mode = json_object_get_int(get(op, "perms"));
        if (!owned || fs::canonical(path) != path || !covers(path.native(), directory.native()) ||
            std::any_of(read_only.begin(), read_only.end(), [&](const auto &x) { return covers(dest, x); }) ||
            std::any_of(remount_read_only.begin(), remount_read_only.end(), [&](const auto &x) { return covers(dest, x); }))
            throw std::runtime_error("PATH_DENIED: chmod outside writable staging");
        Fd target(open(path.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
        struct stat st {};
        if (fstat(target.get(), &st) < 0 || st.st_uid != getuid() ||
            !(S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink == 1)))
            throw std::runtime_error("PATH_DENIED: invalid chmod target");
        if (chmod(("/proc/self/fd/" + std::to_string(target.get())).c_str(), mode) < 0)
            system_error("chmod guest staging");
        return;
    }
    if (kind == "remount-ro") {
        if (!fs::exists(real_guest_path(dest)))
            throw std::runtime_error("PATH_DENIED: missing remount target " + dest);
        remount_read_only.insert(dest);
        if (!real_mounts)
            degraded.insert("read-only remount unavailable");
        return;
    }
    const bool readonly = kind.substr(0, 3) == "ro-";
    if (dest == "/") {
        if (kind == "dir")
            return;
        if (!bind_kind(kind))
            throw std::runtime_error("PATH_DENIED: replacing the guest root requires an allowed directory bind");
        const auto source = sources.named(bytes(get(op, "src")));
        if (source == "/" || !fs::is_directory(source))
            throw std::runtime_error("PATH_DENIED: a root bind must use an allowed session directory");
        root = source;
        private_root_ = false;
        binds.clear();
        read_only.clear();
        remount_read_only.clear();
        if (readonly) {
            read_only.insert("/");
            if (!real_mounts)
                degraded.insert("read-only bind unavailable");
        }
        return;
    }
    const auto *mode = get(op, "perms");
    const mode_t perms = mode ? json_object_get_int(mode) : 0755;
    const mode_t parent_mode = mode ? 0700 | ((perms & 0070) ? 0050 : 0) | ((perms & 0007) ? 0005 : 0) : 0755;
    fs::path source;
    if (bind_kind(kind)) {
        try {
            source = sources.named(bytes(get(op, "src")));
        } catch (const fs::filesystem_error &error) {
            if (missing_path(error) && kind.substr(kind.size() - 4) == "-try")
                return;
            throw;
        }
    } else if (fd_bind_kind(kind)) {
        source = sources.opened(fds[json_object_get_int(get(op, "fd"))].get());
    }
    parents(dest, parent_mode);
    if (!source.empty()) {
        sources.prepare_checkout(source, dest);
        mount(dest, source, false, readonly);
        if (kind.substr(0, 4) == "dev-")
            degraded.insert("host devices exposed by bind");
    } else if (payload_kind(kind)) {
        const auto data = read_payload(fds[json_object_get_int(get(op, "fd"))].get(), max_payload);
        auto file = temp_file(directory, "data-");
        write_all(file.fd.get(), data);
        if (fchmod(file.fd.get(), mode ? perms : 0644) < 0)
            system_error("chmod payload");
        mount(dest, file.name, true, kind == "ro-bind-data");
    } else if (kind == "tmpfs") {
        mount(dest, stage_dir(perms), true);
        degraded.insert("tmpfs backed by a private disk directory");
    } else if (kind == "dir") {
        const auto [path, private_source] = lookup(dest);
        if (fs::is_symlink(path) || (fs::exists(path) && !fs::is_directory(path)))
            throw std::runtime_error("PATH_DENIED: invalid directory target " + dest);
        if (!fs::exists(path)) {
            if (private_source)
                make_directory(path, perms);
            else
                mount(dest, stage_dir(perms), true);
        }
    } else if (kind == "symlink") {
        const auto [path, private_source] = lookup(dest);
        if (!private_source || fs::is_symlink(path) || fs::exists(path) ||
            std::any_of(binds.begin(), binds.end(), [&](const auto &bind) { return bind.dest == dest; }))
            throw std::runtime_error("PATH_DENIED: cannot create symlink at " + dest);
        fs::create_symlink(bytes(get(op, "target")), path);
    } else if (kind == "proc") {
        mount(dest, "/proc", false, real_mounts);
        degraded.insert(real_mounts ? "shared host /proc (read-only)" : "host proc exposed");
    } else if (kind == "dev") {
        const auto device_directory = stage_dir(0755);
        make_directory(device_directory / "shm", 0700);
        mount(dest, device_directory, true);
        for (const auto *node : {"null", "zero", "full", "random", "urandom", "tty"}) {
            const auto path = fs::path("/dev") / node;
            if (fs::is_character_file(path))
                mount(dest + "/" + node, path);
        }
        degraded.insert("minimal host dev nodes exposed");
        degraded.insert("default /dev/shm backed by a private disk directory");
        if (sources.pty_paths) {
            mount(dest + "/ptmx", sources.pty_paths->first);
            mount(dest + "/pts", sources.pty_paths->second);
            degraded.insert("host devpts shared");
        } else if (!sources.pty_error.empty()) {
            degraded.insert("host PTY unavailable: " + sources.pty_error);
        }
    }
}

void RootFS::mount_virgl(const fpc_gpu::Endpoint &server, const fs::path &work)
{
    if (server.path.empty())
        return;
    const auto token = work / "run/virgl";
    const auto marker = std::find_if(binds.begin(), binds.end(), [&](const auto &bind) {
        return bind.source == token && (bind.dest == fpc_gpu::guest_dir || bind.dest == token.native());
    });
    if (marker == binds.end() || !read_only.count(marker->dest) || !server.available())
        return;
    // Pin only the explicitly selected service. The parent directory and
    // any sibling sockets stay outside the broker source allowlist.
    mount(marker->dest + "/vtest", server.path, false, true);
}

void RootFS::mount_gpu(const Sources &sources)
{
    if (sources.gpu_devices.empty())
        return;
    const auto dev = std::find_if(binds.begin(), binds.end(), [](const auto &bind) { return bind.dest == "/dev"; });
    const auto overlay = std::find_if(binds.begin(), binds.end(), [](const auto &bind) { return bind.dest == "/work/gpu"; });
    if (dev == binds.end() || !dev->private_source || overlay == binds.end() || overlay->source != sources.android_gpu)
        return;
    for (const auto &device : sources.gpu_devices) {
        parents(device.native());
        mount(device.native(), device);
    }
    const char *pci_inventory = "/proc/bus/pci/devices";
    if (std::any_of(binds.begin(), binds.end(), [](const auto &bind) { return bind.dest == "/proc"; }) &&
        access(pci_inventory, R_OK) < 0) {
        const auto empty = directory / "pci-devices";
        auto fd = checked_fd(open(empty.c_str(), O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0400), "create PCI view");
        parents(pci_inventory);
        mount(pci_inventory, empty, true);
    }
}

}
