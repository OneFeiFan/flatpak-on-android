#include "native-chroot.hh"
#include "native-gpu-stage.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <variant>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace fpc;
using Clock = std::chrono::steady_clock;
constexpr auto setup_timeout = std::chrono::seconds(15);

void require(bool condition)
{
    if (!condition)
        throw std::runtime_error("SPEC_INVALID: invalid launch request");
}

std::string_view text(json_object *value)
{
    const auto str = bytes(value);
    require(str.find('\0') == std::string_view::npos);
    return str;
}

int integer(json_object *value, int min, int max)
{
    require(json_object_is_type(value, json_type_int));
    const auto result = json_object_get_int64(value);
    require(result >= min && result <= max);
    return static_cast<int>(result);
}

template <typename Function>
void each(json_object *value, Function process)
{
    require(json_object_is_type(value, json_type_array));
    for (std::size_t i = 0; i < json_object_array_length(value); ++i)
        process(json_object_array_get_idx(value, i));
}

std::vector<std::string> strings(json_object *values)
{
    std::vector<std::string> result;
    each(values, [&](auto *value) { result.emplace_back(text(value)); });
    return result;
}

bool channel_name(std::string_view name)
{
    return one_of(name, {"info-fd", "json-status-fd", "block-fd", "sync-fd"});
}

bool degraded_option(std::string_view name)
{
    return one_of(name, {"unshare-all", "unshare-user", "unshare-user-try", "unshare-pid", "unshare-net",
                         "unshare-ipc", "unshare-uts", "unshare-cgroup", "unshare-cgroup-try",
                         "disable-userns", "assert-userns-disabled", "share-net", "as-pid-1",
                         "cap-add", "cap-drop", "uid", "gid", "hostname", "seccomp", "add-seccomp-fd",
                         "not-a-security-boundary", "tmpfs size limit unavailable"});
}

struct Request {
    std::vector<std::string> argv;
    std::string environment, cwd = "/";
    std::set<std::string> locks, degraded, lifecycle;
    json_object *ops = nullptr;
    std::vector<std::pair<int, int>> forwards;
    int info_slot = -1, status_slot = -1, block_slot = -1;
};

Request parse_request(json_object *frame, const std::vector<Fd> &fds)
{
    require(integer(get(frame, "version"), 0, INT_MAX) == protocol_version);
    const int count = static_cast<int>(fds.size());
    require(integer(get(frame, "fd_count"), 3, max_fds) == count);
    const auto slot_index = [&](json_object *value) { return integer(value, 3, count - 1); };
    Request req;
    req.argv = strings(get(frame, "argv"));
    require(!req.argv.empty() && !req.argv.front().empty());
    // Empty names are forbidden below. A private first record in the setup
    // stream keeps the executable name intact for both launch backends.
    if (auto *name = get(frame, "argv0"))
        req.environment.append("=argv0=").append(text(name)).push_back('\0');
    if (auto *cwd = get(frame, "cwd"))
        req.cwd = guest_path(text(cwd));

    auto *env = get(frame, "env");
    require(json_object_is_type(env, json_type_object));
    json_object_object_foreach(env, key, value) {
        const std::string_view name(key);
        require(!name.empty() && name.find('=') == std::string_view::npos);
        req.environment.append(name).append("=").append(text(value)).push_back('\0');
    }
    each(get(frame, "locks"), [&](auto *value) { req.locks.insert(guest_path(text(value))); });

    std::set<int> used_slots;
    req.ops = get(frame, "ops");
    each(req.ops, [&](auto *op) {
        require(json_object_is_type(op, json_type_object));
        const auto kind = text(get(op, "op"));
        require(bind_kind(kind) || fd_bind_kind(kind) || payload_kind(kind) || directory_kind(kind) ||
                kind == "symlink" || kind == "chmod");
        require(guest_path(text(get(op, "dest"))) != guest_exec);
        if (bind_kind(kind))
            guest_path(text(get(op, "src")));
        if (fd_bind_kind(kind) || payload_kind(kind))
            used_slots.insert(slot_index(get(op, "fd")));
        if (kind == "symlink")
            require(!text(get(op, "target")).empty());
        json_object *perms;
        if (json_object_object_get_ex(op, "perms", &perms))
            integer(perms, 0, 0777);
        else
            require(kind != "chmod");
    });

    std::set<int> channel_slots;
    auto *channels = get(frame, "channels");
    require(json_object_is_type(channels, json_type_object));
    json_object_object_foreach(channels, name, indices) {
        require(channel_name(name));
        const auto check_channel = [&](json_object *value) {
            const int slot = slot_index(value);
            require(channel_slots.insert(slot).second);
            used_slots.insert(slot);
            const auto flags = fcntl(fds[slot].get(), F_GETFL);
            if (flags < 0)
                system_error("fcntl channel");
            const auto access = flags & O_ACCMODE;
            if (one_of(name, {"info-fd", "json-status-fd"}))
                require(access != O_RDONLY && !(flags & O_PATH));
            if (std::string_view(name) == "block-fd")
                require(access != O_WRONLY && !(flags & O_PATH));
            return slot;
        };
        if (std::string_view(name) == "sync-fd") {
            require(json_object_is_type(indices, json_type_array) && json_object_array_length(indices));
            each(indices, check_channel);
        } else {
            const int slot = check_channel(indices);
            if (std::string_view(name) == "info-fd") req.info_slot = slot;
            else if (std::string_view(name) == "json-status-fd") req.status_slot = slot;
            else req.block_slot = slot;
        }
    }

    json_object *forwards = nullptr;
    std::set<int> used_targets;
    if (json_object_object_get_ex(frame, "forward_fds", &forwards)) {
        each(forwards, [&](auto *mapping) {
            require(json_object_is_type(mapping, json_type_array) && json_object_array_length(mapping) == 2);
            const int slot = slot_index(json_object_array_get_idx(mapping, 0));
            const int target = integer(json_object_array_get_idx(mapping, 1), 3, INT_MAX);
            require(used_slots.insert(slot).second && used_targets.insert(target).second);
            req.forwards.emplace_back(slot, target);
        });
    }
    for (auto &value : strings(get(frame, "lifecycle"))) {
        require(one_of(value, {"die-with-parent", "new-session"}));
        req.lifecycle.insert(std::move(value));
    }
    for (auto &value : strings(get(frame, "degraded"))) {
        require(degraded_option(value));
        req.degraded.insert(std::move(value));
    }
    return req;
}

struct Options {
    fs::path endpoint, proot, helper, identity, gpu, chroot_socket, chroot_runtime;
    fpc_gpu::Endpoint virgl;
    std::vector<fs::path> allowed, installations;
    std::vector<std::pair<std::string, fs::path>> mappings;
    std::string backend = "proot";
    bool host_pty = false, kill_on_exit = false, limit_proxy_root_binds = false;
};

void private_directory(const fs::path &path, mode_t forbidden)
{
    struct stat attrs {};
    if (stat(path.c_str(), &attrs) < 0)
        system_error("stat private directory");
    if (!S_ISDIR(attrs.st_mode) || attrs.st_uid != getuid() || (attrs.st_mode & forbidden))
        throw std::runtime_error("expected a private directory owned by the Broker UID: " + path.string());
}

Options options(int argc, char **argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view token(argv[i]);
        const auto equal = token.find('=');
        const auto option = token.substr(0, equal);
        bool inline_value = equal != std::string_view::npos;
        const auto read = [&]() -> std::string {
            if (inline_value) {
                inline_value = false;
                return std::string(token.substr(equal + 1));
            }
            if (++i == argc)
                throw std::runtime_error("missing operand for " + std::string(option));
            return argv[i];
        };
        if (option == "--socket") opts.endpoint = read();
        else if (option == "--proot") opts.proot = read();
        else if (option == "--guest-exec") opts.helper = read();
        else if (option == "--allow-source") opts.allowed.emplace_back(read());
        else if (option == "--link2symlink-installation") opts.installations.emplace_back(read());
        else if (option == "--map-source") {
            const auto guest = read();
            opts.mappings.emplace_back(guest, read());
        } else if (option == "--app-backend") opts.backend = read();
        else if (option == "--chroot-socket") opts.chroot_socket = read();
        else if (option == "--chroot-runtime-dir") opts.chroot_runtime = read();
        else if (option == "--proxy-identities") opts.identity = read();
        else if (option == "--android-gpu") opts.gpu = read();
        else if (option == "--virgl-socket") opts.virgl = fpc_gpu::Endpoint::capture(read());
        else if (option == "--host-pty") opts.host_pty = true;
        else if (option == "--kill-on-exit") opts.kill_on_exit = true;
        else if (option == "--limit-proxy-root-binds") opts.limit_proxy_root_binds = true;
        else throw std::runtime_error("unknown option: " + std::string(option));
        if (inline_value)
            throw std::runtime_error("unexpected value for " + std::string(option));
    }
    if (opts.endpoint.filename() != "broker.sock" || opts.helper.empty() || opts.allowed.empty())
        throw std::runtime_error("--socket must name broker.sock and --guest-exec and --allow-source are required");
    if (!one_of(opts.backend, {"proot", "chroot", "auto"}))
        throw std::runtime_error("unknown application backend: " + opts.backend);
    if (sizeof(void *) != 8)
        throw std::runtime_error("the broker requires 64-bit Linux");
    opts.endpoint = fs::absolute(opts.endpoint);
    private_directory(opts.endpoint.parent_path(), 0077);
    if (!opts.identity.empty())
        private_directory(opts.identity, 0077);
    opts.helper = fs::canonical(opts.helper);
    if (access(opts.helper.c_str(), X_OK) < 0)
        system_error("guest-exec must be executable");
    return opts;
}

void log_record(json_object *record)
{
    static std::mutex mutex;
    const std::lock_guard<std::mutex> guard(mutex);
    write_all(STDERR_FILENO, encode_json(record) + '\n');
}

struct Backend {
    std::vector<std::string> proot;
    std::optional<ChrootBackend> chroot;
};

Backend select_backend(const Options &opts)
{
    std::string reason;
    Backend backend;
    if (opts.backend != "proot") {
        if (getuid() == 0)
            throw std::runtime_error("Chroot and automatic backend selection require an ordinary Broker UID");
        if (opts.backend == "chroot" && (!opts.gpu.empty() || opts.kill_on_exit))
            throw std::runtime_error("the Chroot backend uses its host service for process cleanup and does not expose KGSL");
        try {
            if (opts.chroot_socket.empty())
                throw std::runtime_error("no host Chroot socket was supplied");
            if (!opts.gpu.empty())
                throw std::runtime_error("the staged KGSL renderer requires PRoot");
            ChrootBackend chroot {opts.chroot_socket, {}};
            if (!opts.chroot_runtime.empty()) {
                chroot.runtime = fs::canonical(opts.chroot_runtime);
                private_directory(chroot.runtime, 0022);
            }
            chroot.check(opts.helper, opts.endpoint.parent_path());
            backend.chroot = std::move(chroot);
        } catch (const std::exception &error) {
            if (opts.backend == "chroot")
                throw std::runtime_error(std::string("cannot use Chroot mount service: ") + error.what());
            reason = error.what();
        }
    } else if (!opts.chroot_socket.empty() || !opts.chroot_runtime.empty()) {
        throw std::runtime_error("Chroot options require --app-backend=chroot or --app-backend=auto");
    }
    if (!backend.chroot) {
        if (opts.proot.empty() || access(opts.proot.c_str(), X_OK) < 0) {
            const auto hint = reason.empty() ? "" : "Chroot unavailable (" + reason + "). ";
            throw std::runtime_error(hint + "the PRoot backend needs an executable --proot path");
        }
        backend.proot.push_back(fs::canonical(opts.proot));
        if (opts.kill_on_exit)
            backend.proot.emplace_back("--kill-on-exit");
    }
    if (opts.backend == "auto") {
        auto info = object();
        set(info.get(), "event", string("app-backend"));
        set(info.get(), "requested", string("auto"));
        set(info.get(), "selected", string(backend.chroot ? "chroot" : "proot"));
        set(info.get(), "fallback_reason", reason.empty() ? null() : string(reason));
        log_record(info.get());
    }
    return backend;
}

class PRootProcess {
public:
    explicit PRootProcess(pid_t pid) : pid_(pid) {}
    PRootProcess(PRootProcess &&other) noexcept : pid_(std::exchange(other.pid_, -1)) {}
    ~PRootProcess()
    {
        if (pid_ < 0)
            return;
        // Keep the child unreaped until its process group has been stopped.
        if (kill(-pid_, SIGKILL) < 0 && errno == ESRCH)
            kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
    std::optional<int> status() const
    {
        siginfo_t info {};
        if (waitid(P_PID, pid_, &info, WEXITED | WNOHANG | WNOWAIT) < 0) {
            if (errno == EINTR)
                return {};
            system_error("waitid");
        }
        if (!info.si_pid)
            return {};
        return info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
    }
private:
    pid_t pid_;
};

std::vector<char *> pointers(std::vector<std::string> &values)
{
    std::vector<char *> result;
    for (auto &value : values)
        result.push_back(value.data());
    result.push_back(nullptr);
    return result;
}

PRootProcess spawn_proot(const RootFS &tree, const Request &req, const std::vector<std::string> &proot,
                         const std::array<int, 3> &streams, int pid_fd, int env_fd, int block_fd,
                         const std::vector<std::pair<int, int>> &forwards)
{
    auto launch = proot;
    launch.insert(launch.end(), {"-r", tree.root, "-w", req.cwd});
    for (const auto &bind : tree.binds)
        launch.insert(launch.end(), {"-b", bind.source.string() + ':' + bind.dest + '!'});
    launch.emplace_back(guest_exec);
    std::vector<int> inherited {pid_fd, env_fd};
    if (!forwards.empty()) {
        launch.insert(launch.end(), {"--forward-fds", std::to_string(forwards.size())});
        for (const auto &[source, target] : forwards) {
            launch.insert(launch.end(), {std::to_string(source), std::to_string(target)});
            inherited.push_back(source);
        }
    }
    if (block_fd >= 0)
        inherited.push_back(block_fd);
    launch.insert(launch.end(), {std::to_string(pid_fd), std::to_string(block_fd), std::to_string(env_fd)});
    launch.insert(launch.end(), req.argv.begin(), req.argv.end());
    std::vector<std::string> environment {"PATH=/bin:/usr/bin", "PROOT_TMP_DIR=" + tree.directory.string()};
    auto argv = pointers(launch);
    auto envp = pointers(environment);
    const auto *command = argv.front();
    const auto *arguments = argv.data();
    const auto *environment_ptr = envp.data();
    sigset_t unblocked;
    sigemptyset(&unblocked);
    struct sigaction default_pipe {};
    default_pipe.sa_handler = SIG_DFL;
    sigemptyset(&default_pipe.sa_mask);
    const pid_t child = fork();
    if (child < 0)
        system_error("fork PRoot");
    if (!child) {
        if (setsid() < 0 || sigprocmask(SIG_SETMASK, &unblocked, nullptr) < 0 ||
            sigaction(SIGPIPE, &default_pipe, nullptr) < 0)
            _exit(125);
        for (int i = 0; i < 3; ++i) {
            if (dup2(streams[i], i) < 0)
                _exit(125);
        }
        for (const int fd : inherited) {
            if (fcntl(fd, F_SETFD, 0) < 0)
                _exit(125);
        }
        execve(command, arguments, environment_ptr);
        _exit(errno == ENOENT ? 127 : 126);
    }
    return PRootProcess(child);
}

using Child = std::variant<PRootProcess, ChrootProcess>;

void poll_events(pollfd *events, nfds_t count, int timeout)
{
    if (poll(events, count, timeout) < 0 && errno != EINTR)
        system_error("poll");
}

int wait_for_pid(int fd, int client, const std::atomic<bool> &stopping)
{
    const auto deadline = Clock::now() + setup_timeout;
    while (!stopping && Clock::now() < deadline) {
        pollfd events[] {{client, POLLIN, 0}, {fd, POLLIN, 0}};
        poll_events(events, 2, 100);
        if (events[0].revents)
            throw std::runtime_error("shim disconnected during launch");
        if (events[1].revents) {
            char buffer[32];
            const auto count = read(fd, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR)
                continue;
            int pid = 0;
            if (count > 1 && buffer[count - 1] == '\n') {
                const auto parsed = std::from_chars(buffer, buffer + count - 1, pid);
                if (parsed.ec == std::errc{} && parsed.ptr == buffer + count - 1 && pid > 0)
                    return pid;
            }
            throw std::runtime_error("BACKEND_UNAVAILABLE: guest helper did not report a PID");
        }
    }
    throw std::runtime_error(stopping ? "broker is shutting down" : "BACKEND_UNAVAILABLE: guest startup timed out");
}

struct ProxyRecord {
    fs::path identity;
    fs::path metadata() const { return identity.string() + ".flatpak-info"; }
    ~ProxyRecord()
    {
        if (!identity.empty()) {
            std::error_code error;
            fs::remove(identity, error);
            fs::remove(metadata(), error);
        }
    }
};

static std::string trim(std::string_view value)
{
    const auto start = value.find_first_not_of(" \t\r");
    return start == std::string_view::npos ? "" : std::string(value.substr(start, value.find_last_not_of(" \t\r") - start + 1));
}

void register_identity(ProxyRecord &record, fs::path directory, int pid, const RootFS &tree, bool is_proxy)
{
    if (directory.empty())
        return;
    try {
        const auto file = tree.real_guest_path("/.flatpak-info");
        if (!fs::is_regular_file(file))
            return;
        const auto fd = checked_fd(open(file.c_str(), O_RDONLY | O_CLOEXEC), "open Flatpak metadata");
        const auto data = read_payload(fd.get(), max_payload);
        std::istringstream ini(data);
        std::string line, application;
        bool section = false;
        while (std::getline(ini, line)) {
            auto stripped = trim(line);
            if (!stripped.empty() && stripped.front() == '[')
                section = stripped == "[Application]";
            else if (section) {
                const auto separator = stripped.find_first_of("=:");
                if (separator != std::string::npos && trim(std::string_view(stripped).substr(0, separator)) == "name") {
                    application = trim(std::string_view(stripped).substr(separator + 1));
                    break;
                }
            }
        }
        if (!app_id(application))
            return;
        // A D-Bus connection identifies the proxy, not the application process.
        // Keep a separate short-lived launch record for PID-sensitive portals.
        if (!is_proxy) {
            directory /= "applications";
            if (mkdir(directory.c_str(), 0700) < 0 && errno != EEXIST)
                system_error("mkdir application identities");
            if (fs::is_symlink(directory))
                throw std::runtime_error("invalid identity directory");
            private_directory(directory, 0077);
        }
        const auto stat = checked_fd(open(("/proc/" + std::to_string(pid) + "/stat").c_str(), O_RDONLY | O_CLOEXEC),
                                     "open proxy stat");
        auto proc = read_payload(stat.get(), 8192);
        const auto tail = proc.rfind(") ");
        if (tail == std::string::npos)
            throw std::runtime_error("invalid proxy stat");
        std::istringstream suffix(proc.substr(tail + 2));
        std::string start_time;
        for (int i = 0; i < 20; ++i) {
            if (!(suffix >> start_time))
                throw std::runtime_error("missing proxy start time");
        }
        if (start_time.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("invalid proxy start time");
        record.identity = directory / (std::to_string(pid) + "." + start_time);
        auto metadata = checked_fd(open(record.metadata().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600),
                                   "open proxy metadata");
        write_all(metadata.get(), data);
        auto staging = temp_file(directory, ".identity-");
        try {
            write_all(staging.fd.get(), application);
            fs::rename(staging.name, record.identity);
        } catch (...) {
            std::error_code ignore;
            fs::remove(staging.name, ignore);
            throw;
        }
    } catch (const std::exception &error) {
        const auto message = "Unable to record Flatpak identity " + std::to_string(pid) + ": " + error.what() + '\n';
        if (write(STDERR_FILENO, message.data(), message.size()) < 0) {}
    }
}

int launch(int client, const Request &req, std::vector<Fd> &fds, RootFS &tree, const Options &opts,
           const Backend &backend, const std::atomic<bool> &stopping)
{
    if (!fs::is_directory(tree.real_guest_path(req.cwd)))
        throw std::runtime_error("PATH_DENIED: working directory is missing: " + req.cwd);
    std::vector<Fd> locks;
    for (const auto &lock : req.locks) {
        auto file = checked_fd(open(tree.real_guest_path(lock).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK),
                               "open deployment lock");
        struct flock read_lock {};
        read_lock.l_type = F_RDLCK;
        read_lock.l_whence = SEEK_SET;
        if (fcntl(file.get(), F_OFD_SETLK, &read_lock) < 0)
            system_error("F_OFD_SETLK");
        locks.push_back(std::move(file));
    }
    tree.mount(guest_exec, opts.helper, false, tree.real_mounts);
    const int block_fd = req.block_slot < 0 ? -1 : fds[req.block_slot].get();
    std::vector<std::pair<int, int>> forwards;
    for (const auto &[slot, target] : req.forwards)
        forwards.emplace_back(fds[slot].get(), target);
    int report[2];
    if (pipe2(report, O_CLOEXEC) < 0)
        system_error("pipe2 guest PID");
    auto pid_read = Fd(report[0]);
    auto pid_write = Fd(report[1]);
    auto environment = anonymous_file(tree.directory);
    write_all(environment.get(), req.environment);
    if (lseek(environment.get(), 0, SEEK_SET) < 0)
        system_error("rewind environment");
    const std::array<int, 3> streams {fds[0].get(), fds[1].get(), fds[2].get()};
    ProxyRecord identity;
    auto process = backend.chroot ?
        Child(backend.chroot->spawn(tree, req.cwd, req.argv, streams, pid_write.get(), environment.get(), block_fd, forwards)) :
        Child(spawn_proot(tree, req, backend.proot, streams, pid_write.get(), environment.get(), block_fd, forwards));
    pid_write.reset();
    environment.reset();
    for (const auto &mapping : req.forwards)
        fds[mapping.first].reset();
    const int pid = wait_for_pid(pid_read.get(), client, stopping);
    register_identity(identity, opts.identity, pid, tree, fs::path(req.argv.front()).filename() == "xdg-dbus-proxy");
    if (req.info_slot >= 0) {
        write_all(fds[req.info_slot].get(), "{\n    \"child-pid\": " + std::to_string(pid) + "\n}\n");
        fds[req.info_slot].reset();
    }
    if (req.status_slot >= 0)
        write_all(fds[req.status_slot].get(), "{\"child-pid\":" + std::to_string(pid) + "}\n");
    for (;;) {
        const auto status = std::visit([](auto &child) { return child.status(); }, process);
        if (status) {
            if (req.status_slot >= 0)
                write_all(fds[req.status_slot].get(), "{\"exit-code\":" + std::to_string(*status) + "}\n");
            return *status;
        }
        if (stopping)
            throw std::runtime_error("broker is shutting down");
        pollfd event {client, POLLIN, 0};
        poll_events(&event, 1, 100);
        if (event.revents)
            throw std::runtime_error("shim disconnected while application was running");
    }
}

bool omit_proxy_root_bind(json_object *op)
{
    if (!one_of(bytes(get(op, "op")), {"bind", "ro-bind"}))
        return false;
    const auto dest = bytes(get(op, "dest"));
    return dest == bytes(get(op, "src")) && dest != "/" && std::count(dest.begin(), dest.end(), '/') == 1 &&
           !one_of(dest, {"/etc", "/lib", "/lib64", "/proc", "/usr", "/work"});
}

int handle(int connection, const Options &opts, const Sources &sources, const Backend &backend,
           const std::atomic<bool> &stopping)
{
    const auto peer = peer_credentials(connection);
    if (peer.uid != getuid())
        throw std::runtime_error("peer UID does not match broker UID");
    const auto deadline = Clock::now() + setup_timeout;
    for (;;) {
        if (stopping)
            throw std::runtime_error("broker is shutting down");
        if (Clock::now() >= deadline)
            throw std::runtime_error("launch request timed out");
        pollfd event {connection, POLLIN, 0};
        poll_events(&event, 1, 100);
        if (event.revents)
            break;
    }
    auto frame = receive_frame(connection);
    auto req = parse_request(frame.request.get(), frame.fds);
    TempDir staging(opts.endpoint.parent_path(), "launch-");
    RootFS tree(staging.path, backend.chroot.has_value());
    const auto command = fs::path(req.argv.front()).filename().string();
    const bool limit_proxy = opts.limit_proxy_root_binds && command == "xdg-dbus-proxy";
    each(req.ops, [&](auto *op) {
        if (limit_proxy && omit_proxy_root_bind(op)) {
            tree.degraded.insert("D-Bus proxy root binds limited to the prepared session");
            return;
        }
        try {
            tree.apply(op, frame.fds, sources);
        } catch (const std::exception &error) {
            throw std::runtime_error(std::string(bytes(get(op, "op"))) + ' ' +
                                     std::string(bytes(get(op, "dest"))) + ": " + error.what());
        }
    });
    tree.mount_gpu(sources);
    tree.mount_virgl(opts.virgl, opts.endpoint.parent_path().parent_path());
    req.degraded.merge(tree.degraded);
    if (!req.lifecycle.count("new-session"))
        req.degraded.insert("backend creates a separate terminal session");
    auto details = object();
    set(details.get(), "backend", string(tree.real_mounts ? "chroot" : "proot"));
    set(details.get(), "uid", number(peer.uid));
    set(details.get(), "command", string(command));
    set(details.get(), "isolation", boolean(false));
    if (tree.real_mounts)
        set(details.get(), "mount_namespace", string("private"));
    auto degraded = array();
    for (const auto &reason : req.degraded)
        append(degraded.get(), string(reason));
    set(details.get(), "degraded", std::move(degraded));
    log_record(details.get());
    return launch(connection, req, frame.fds, tree, opts, backend, stopping);
}

void respond(Fd connection, const Options &opts, const Sources &sources, const Backend &backend,
             const std::atomic<bool> &stopping) noexcept
{
    try {
        auto reply = object();
        try {
            set(reply.get(), "exit_code", number(handle(connection.get(), opts, sources, backend, stopping)));
        } catch (const std::exception &error) {
            set(reply.get(), "error", string(error.what()));
        }
        send_frame(connection.get(), reply.get());
    } catch (const std::exception &) {
        // A disconnected shim cannot receive status. Descriptors and launch state are already closed.
    }
}

class Server {
public:
    Server(const Options &opts, const Sources &sources, const Backend &backend)
        : opts_(opts), sources_(sources), backend_(backend), listener_(unix_socket())
    {
        const auto address = unix_address(opts_.endpoint);
        if (bind(listener_.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
            system_error("bind broker socket");
    }
    ~Server()
    {
        stopping_ = true;
        unlink(opts_.endpoint.c_str());
        for (auto &worker : workers_)
            worker.thread.join();
    }
    void run()
    {
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGINT);
        sigaddset(&signals, SIGTERM);
        const int error = pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        if (error)
            throw std::system_error(error, std::generic_category(), "pthread_sigmask");
        auto shutdown_signal = checked_fd(signalfd(-1, &signals, SFD_CLOEXEC), "signalfd");
        if (chmod(opts_.endpoint.c_str(), 0600) < 0 || listen(listener_.get(), SOMAXCONN) < 0)
            system_error("listen on broker socket");
        for (;;) {
            pollfd events[] {{shutdown_signal.get(), POLLIN, 0}, {listener_.get(), POLLIN, 0}};
            poll_events(events, 2, 200);
            if (events[0].revents)
                return;
            for (auto worker = workers_.begin(); worker != workers_.end();) {
                if (*worker->done) {
                    worker->thread.join();
                    worker = workers_.erase(worker);
                } else {
                    ++worker;
                }
            }
            if (!events[1].revents)
                continue;
            Fd client(accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC));
            if (!client) {
                if (errno == EINTR || errno == ECONNABORTED)
                    continue;
                system_error("accept broker client");
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            workers_.push_back({done, {}});
            try {
                workers_.back().thread = std::thread([this, done, connection = std::move(client)]() mutable {
                    respond(std::move(connection), opts_, sources_, backend_, stopping_);
                    *done = true;
                });
            } catch (...) {
                workers_.pop_back();
                throw;
            }
        }
    }
private:
    struct Worker {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };
    const Options &opts_;
    const Sources &sources_;
    const Backend &backend_;
    Fd listener_;
    std::atomic<bool> stopping_ {false};
    std::vector<Worker> workers_;
};

}

int main(int argc, char **argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            write_all(STDOUT_FILENO, "usage: flatpak-compat-broker --socket PATH --guest-exec PATH --allow-source PATH "
                                     "[--app-backend proot|chroot|auto] [--proot PATH] [--chroot-socket PATH] "
                                     "[--virgl-socket PATH]\n");
            return 0;
        }
        const auto opts = options(argc, argv);
        const auto backend = select_backend(opts);
        const Sources sources(opts.allowed, opts.mappings, opts.installations, opts.host_pty, opts.gpu);
        Server server(opts, sources, backend);
        server.run();
        return 0;
    } catch (const std::exception &error) {
        const auto message = std::string("flatpak-compat-broker: ") + error.what() + '\n';
        if (write(STDERR_FILENO, message.data(), message.size()) < 0) {}
        return 2;
    }
}
