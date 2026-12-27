#include "native-wire.hh"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace fpc;

std::string read_arguments(int fd, std::size_t limit)
{
    auto data = read_payload(fd, limit);
    if (data.empty() || data.back() != '\0')
        throw std::runtime_error("FD_INVALID: --args must be NUL terminated");
    return data;
}

class Arguments {
public:
    Arguments(int argc, char **argv) : queue_(argv + 1, argv + argc)
    {
        for (char **entry = environ; *entry; ++entry) {
            const std::string value(*entry);
            const auto separator = value.find('=');
            if (separator != std::string::npos)
                set(env_.get(), value.substr(0, separator).c_str(), string(value.substr(separator + 1)));
        }
    }

    Json parse()
    {
        while (!queue_.empty() && queue_.front().rfind("--", 0) == 0) {
            const std::string name = take("").substr(2);
            if (name.empty())
                break;
            option(name);
        }
        if (queue_.empty() || perms_ >= 0 || size_pending_)
            throw std::runtime_error("SPEC_INVALID: missing command or unused --perms/--size");

        auto argv = array();
        for (const auto &value : queue_)
            append(argv.get(), string(value));
        auto degraded = array();
        for (const auto &value : degraded_)
            append(degraded.get(), string(value));
        auto forwarded = inherited();
        auto result = object();
        set(result.get(), "version", number(protocol_version));
        set(result.get(), "fd_count", number(static_cast<int>(fds.size())));
        set(result.get(), "argv", std::move(argv));
        if (argv0_)
            set(result.get(), "argv0", std::move(argv0_));
        set(result.get(), "env", std::move(env_));
        set(result.get(), "cwd", std::move(cwd_));
        set(result.get(), "ops", std::move(ops_));
        set(result.get(), "locks", std::move(locks_));
        set(result.get(), "channels", std::move(channels_));
        set(result.get(), "lifecycle", std::move(lifecycle_));
        set(result.get(), "degraded", std::move(degraded));
        set(result.get(), "forward_fds", std::move(forwarded));
        return result;
    }

    std::vector<int> fds {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    bool dies_with_parent = false;

private:
    std::string take(const std::string &option)
    {
        if (queue_.empty())
            throw std::runtime_error("SPEC_INVALID: --" + option + " missing operand");
        auto value = std::move(queue_.front());
        queue_.pop_front();
        return value;
    }

    int descriptor(const std::string &option)
    {
        const auto value = take(option);
        struct stat status {};
        char *end = nullptr;
        errno = 0;
        const long fd = strtol(value.c_str(), &end, 10);
        if (end == value.c_str() || *end || errno || fd < 0 || fd > INT32_MAX ||
            fstat(static_cast<int>(fd), &status) < 0)
            throw std::runtime_error("FD_INVALID: " + value);
        setup_fds_.insert(static_cast<int>(fd));
        return static_cast<int>(fd);
    }

    int attach(int fd)
    {
        auto old = std::find(fds.begin(), fds.end(), fd);
        if (old != fds.end())
            return static_cast<int>(old - fds.begin());
        if (fds.size() == max_fds)
            throw std::runtime_error("FD_INVALID: too many descriptors");
        const int index = static_cast<int>(fds.size());
        fds.push_back(fd);
        return index;
    }

    Json inherited()
    {
        const auto close_directory = [](DIR *handle) { closedir(handle); };
        std::unique_ptr<DIR, decltype(close_directory)> directory(opendir("/proc/self/fd"), close_directory);
        if (!directory)
            system_error("opendir /proc/self/fd");
        auto result = array();
        for (;;) {
            errno = 0;
            const auto *entry = readdir(directory.get());
            if (!entry) {
                if (errno)
                    system_error("readdir /proc/self/fd");
                break;
            }
            int fd = -1;
            const auto name = std::string_view(entry->d_name);
            const auto end = name.data() + name.size();
            const auto parsed = std::from_chars(name.data(), end, fd);
            if (parsed.ec != std::errc{} || parsed.ptr != end || fd < 0 ||
                fd == dirfd(directory.get()) || setup_fds_.count(fd))
                continue;
            const int flags = fcntl(fd, F_GETFD);
            if (flags < 0 && errno != EBADF)
                system_error("fcntl F_GETFD");
            if (flags < 0 || (flags & FD_CLOEXEC))
                continue;
            auto mapping = array();
            append(mapping.get(), number(attach(fd)));
            append(mapping.get(), number(fd));
            append(result.get(), std::move(mapping));
        }
        return result;
    }

    void expand_args(int fd)
    {
        const auto payload = read_arguments(fd, max_frame - options_size_);
        options_size_ += payload.size();
        std::vector<std::string> options;
        for (std::size_t begin = 0; begin < payload.size();) {
            const auto end = payload.find('\0', begin);
            options.push_back(payload.substr(begin, end - begin));
            begin = end + 1;
        }
        for (auto option = options.rbegin(); option != options.rend(); ++option)
            queue_.push_front(std::move(*option));
    }

    void set_permissions(const std::string &value)
    {
        if (value.empty() || value.find_first_not_of("01234567") != std::string::npos)
            throw std::runtime_error("SPEC_INVALID: invalid octal permissions");
        unsigned mode = 0;
        const auto end = value.data() + value.size();
        if (std::from_chars(value.data(), end, mode, 8).ec != std::errc{} || mode > 0777)
            throw std::runtime_error("SPEC_INVALID: permission bits above 0777 are unsupported");
        perms_ = static_cast<int>(mode);
    }

    void operation(const std::string &name, const char *operand, bool permissions)
    {
        auto record = object();
        set(record.get(), "op", string(name));
        if (operand) {
            if (strcmp(operand, "fd") == 0)
                set(record.get(), operand, number(attach(descriptor(name))));
            else
                set(record.get(), operand, string(take(name)));
        }
        set(record.get(), "dest", string(take(name)));
        if (permissions && perms_ >= 0) {
            set(record.get(), "perms", number(perms_));
            perms_ = -1;
        }
        append(ops_.get(), std::move(record));
    }

    void channel(const std::string &name)
    {
        auto index = number(attach(descriptor(name)));
        if (name != "sync-fd") {
            set(channels_.get(), name.c_str(), std::move(index));
            return;
        }
        if (!get(channels_.get(), "sync-fd"))
            set(channels_.get(), "sync-fd", array());
        append(get(channels_.get(), "sync-fd"), std::move(index));
    }

    void option(const std::string &name)
    {
        if ((size_pending_ && !one_of(name, {"args", "tmpfs", "perms"})) ||
            (perms_ >= 0 && !one_of(name, {"args", "size", "dir", "tmpfs", "file", "bind-data", "ro-bind-data"})))
            throw std::runtime_error("SPEC_INVALID: option cannot consume --perms or --size");
        if (name == "args")
            expand_args(descriptor(name));
        else if (name == "argv0")
            argv0_ = string(take(name));
        else if (name == "size") {
            const auto value = take(name);
            long long bytes = 0;
            const auto end = value.data() + value.size();
            const auto result = std::from_chars(value.data(), end, bytes);
            if (result.ec != std::errc{} || result.ptr != end || bytes <= 0)
                throw std::runtime_error("SPEC_INVALID: invalid tmpfs size");
            size_pending_ = true;
        } else if (name == "chmod") {
            set_permissions(take(name));
            operation(name, nullptr, true);
        } else if (name == "perms")
            set_permissions(take(name));
        else if (one_of(name, {"bind", "bind-try", "ro-bind", "ro-bind-try", "dev-bind", "dev-bind-try"}))
            operation(name, "src", false);
        else if (one_of(name, {"bind-fd", "ro-bind-fd"}))
            operation(name, "fd", false);
        else if (one_of(name, {"file", "bind-data", "ro-bind-data"}))
            operation(name, "fd", true);
        else if (one_of(name, {"dir", "tmpfs", "proc", "dev", "remount-ro"})) {
            if (size_pending_) {
                degraded_.insert("tmpfs size limit unavailable");
                size_pending_ = false;
            }
            operation(name, nullptr, name == "dir" || name == "tmpfs");
        } else if (name == "symlink")
            operation(name, "target", false);
        else if (name == "clearenv")
            env_ = object();
        else if (name == "setenv") {
            const auto key = take(name);
            const auto value = take(name);
            if (key.empty() || key.find('=') != std::string::npos)
                throw std::runtime_error("SPEC_INVALID: invalid environment key");
            set(env_.get(), key.c_str(), string(value));
        } else if (name == "unsetenv")
            json_object_object_del(env_.get(), take(name).c_str());
        else if (name == "chdir")
            cwd_ = string(take(name));
        else if (one_of(name, {"info-fd", "json-status-fd", "block-fd", "sync-fd"}))
            channel(name);
        else if (name == "lock-file")
            append(locks_.get(), string(take(name)));
        else if (one_of(name, {"die-with-parent", "new-session"})) {
            append(lifecycle_.get(), string(name));
            dies_with_parent |= name == "die-with-parent";
        } else if (one_of(name, {"unshare-all", "unshare-user", "unshare-user-try", "unshare-pid",
                                 "unshare-net", "unshare-ipc", "unshare-uts", "unshare-cgroup",
                                 "unshare-cgroup-try", "disable-userns", "assert-userns-disabled",
                                 "share-net", "as-pid-1", "not-a-security-boundary"}))
            degraded_.insert(name);
        else if (one_of(name, {"cap-add", "cap-drop", "uid", "gid", "hostname"})) {
            take(name);
            degraded_.insert(name);
        } else if (one_of(name, {"seccomp", "add-seccomp-fd"})) {
            descriptor(name);
            degraded_.insert(name);
        } else
            throw std::runtime_error("SPEC_INVALID: unsupported option --" + name);
    }

    std::deque<std::string> queue_;
    Json env_ = object();
    Json ops_ = array();
    Json locks_ = array();
    Json channels_ = object();
    Json lifecycle_ = array();
    Json cwd_ {nullptr, &json_object_put};
    Json argv0_ {nullptr, &json_object_put};
    bool size_pending_ = false;
    std::set<int> setup_fds_ {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    std::set<std::string> degraded_;
    std::size_t options_size_ = 0;
    int perms_ = -1;
};

int read_status(int fd)
{
    auto reply = receive_frame(fd);
    if (auto *error = get(reply.request.get(), "error"))
        throw std::runtime_error(std::string(bytes(error)));
    auto *code = get(reply.request.get(), "exit_code");
    if (!json_object_is_type(code, json_type_int))
        throw std::runtime_error("SPEC_INVALID: broker reply has no exit code");
    return json_object_get_int(code);
}

std::filesystem::path invoked_path(const std::string &name)
{
    if (name.find('/') != std::string::npos)
        return std::filesystem::absolute(name);
    if (const char *path = getenv("PATH")) {
        std::string_view rest(path);
        for (;;) {
            const auto separator = rest.find(':');
            auto candidate = std::filesystem::path(rest.substr(0, separator)) / name;
            if (access(candidate.c_str(), X_OK) == 0)
                return std::filesystem::absolute(candidate);
            if (separator == std::string_view::npos)
                break;
            rest.remove_prefix(separator + 1);
        }
    }
    return std::filesystem::absolute(name);
}

int launch(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "flatpak-compat shim 0.1 (bwrap compatibility mode)\n";
        return 0;
    }
    const pid_t parent = getppid();
    Arguments arguments(argc, argv);
    auto request = arguments.parse();
    if (arguments.dies_with_parent) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) < 0)
            system_error("prctl PR_SET_PDEATHSIG");
        if (getppid() != parent)
            return 128 + SIGKILL;
    }
    const auto endpoint = (invoked_path(argv[0]).parent_path() / "broker.sock").string();
    auto connection = connect_unix(endpoint);
    send_frame(connection.get(), request.get(), arguments.fds);
    for (std::size_t i = 3; i < arguments.fds.size(); ++i)
        close(arguments.fds[i]);
    return read_status(connection.get());
}

}

int main(int argc, char **argv)
{
    std::signal(SIGPIPE, SIG_DFL);
    try {
        return launch(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << "flatpak-compat: " << error.what() << '\n';
        return 125;
    }
}
