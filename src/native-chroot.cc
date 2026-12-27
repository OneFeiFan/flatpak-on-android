#include "native-chroot.hh"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <stdexcept>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fpc {

static Fd connect_service(const fs::path &endpoint)
{
    const auto address = unix_address(endpoint);
    auto connection = checked_fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0),
                                 "socket Chroot service");
    if (connect(connection.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
        system_error("connect Chroot service");
    if (peer_credentials(connection.get()).uid != 0)
        throw std::runtime_error("CHROOT_UNAVAILABLE: mount service must run as host root");
    if (fcntl(connection.get(), F_SETFL, 0) < 0)
        system_error("fcntl Chroot service");
    const timeval timeout {5, 0};
    for (const int option : {SO_SNDTIMEO, SO_RCVTIMEO}) {
        if (setsockopt(connection.get(), SOL_SOCKET, option, &timeout, sizeof(timeout)) < 0)
            system_error("setsockopt Chroot service");
    }
    return connection;
}

static bool readable(int fd, int timeout)
{
    pollfd event {fd, POLLIN, 0};
    int ready;
    do {
        ready = poll(&event, 1, timeout);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0)
        system_error("poll Chroot service");
    return ready != 0;
}

ChrootProcess::~ChrootProcess()
{
    if (!connection_ || exit_code_)
        return;
    if (shutdown(connection_.get(), SHUT_WR) < 0)
        return;
    pollfd pending {connection_.get(), POLLIN, 0};
    if (poll(&pending, 1, 2000) > 0) {
        unsigned char reply;
        recv(connection_.get(), &reply, 1, MSG_DONTWAIT);
    }
}

std::optional<int> ChrootProcess::status()
{
    if (exit_code_)
        return exit_code_;
    unsigned char reply;
    const auto size = recv(connection_.get(), &reply, 1, MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EINTR))
        return {};
    if (size < 0)
        system_error("recv Chroot status");
    if (!size)
        throw std::runtime_error("CHROOT_UNAVAILABLE: mount service disconnected during launch");
    exit_code_ = reply;
    return exit_code_;
}

static bool per_app_runtime(const fs::path &backing, const fs::path &runtime)
{
    if (runtime.empty())
        return false;
    const auto path = fs::canonical(backing);
    if (!covers(path.native(), runtime.native()))
        return false;
    const auto relative = path.lexically_relative(runtime);
    auto part = relative.begin();
    if (part == relative.end() || *part++ != ".flatpak" ||
        part == relative.end() || !app_id((part++)->native()) ||
        part == relative.end() || (*part != "tmp" && *part != "xdg-run"))
        return false;
    struct stat attrs {};
    if (stat(path.c_str(), &attrs) < 0)
        system_error("stat per-app runtime");
    return attrs.st_uid == getuid();
}

static void create_target(const fs::path &backing, const fs::path &name, bool directory)
{
    auto base = checked_fd(open(backing.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
                           "open mount target parent");
    if (directory) {
        if (mkdirat(base.get(), name.c_str(), 0755) < 0 && errno != EEXIST)
            system_error("mkdirat mount target");
    } else {
        Fd target(openat(base.get(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!target && errno != EEXIST)
            system_error("openat mount target");
    }
}

static std::vector<Binding> prepare_mounts(const RootFS &tree, const fs::path &runtime)
{
    std::vector<Binding> mounts = tree.binds;
    const auto depth = [](const auto &bind) { return std::count(bind.dest.begin(), bind.dest.end(), '/'); };
    std::stable_sort(mounts.begin(), mounts.end(), [&](const auto &left, const auto &right) {
        return depth(left) < depth(right);
    });
    mounts.insert(mounts.begin(), {"/", tree.root, false});
    for (const auto &path : tree.remount_read_only) {
        if (std::none_of(mounts.begin(), mounts.end(), [&](const auto &mount) { return mount.dest == path; }))
            throw std::runtime_error("CHROOT_UNAVAILABLE: read-only remount requires a mount point");
    }
    for (auto mount = mounts.begin() + 1; mount != mounts.end(); ++mount) {
        const fs::path destination(mount->dest);
        const auto [backing, private_source] = tree.lookup(destination.parent_path().native());
        const auto target = backing / destination.filename();
        if (fs::is_symlink(target)) {
            if (!private_source)
                throw std::runtime_error("CHROOT_UNAVAILABLE: symlink mount target in a shared bind: " + mount->dest);
            fs::remove(target);
        }
        const bool directory = fs::is_directory(mount->source);
        if (!fs::exists(target)) {
            if (!private_source && !per_app_runtime(backing, runtime))
                throw std::runtime_error("CHROOT_UNAVAILABLE: mount target is absent in a shared bind: " + mount->dest);
            create_target(backing, destination.filename(), directory);
        }
        if (fs::is_symlink(target) || directory != fs::is_directory(target))
            throw std::runtime_error("CHROOT_UNAVAILABLE: mount target has the wrong type: " + mount->dest);
    }
    return mounts;
}

static void little_endian(std::string &packet, unsigned value, unsigned length)
{
    for (unsigned i = 0; i < length; ++i)
        packet.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
}
static void encoded(std::string &packet, std::string_view value)
{
    if (value.size() > 65535)
        throw std::runtime_error("CHROOT_UNAVAILABLE: launch argument is too long");
    little_endian(packet, value.size(), 2);
    packet.append(value);
}

ChrootProcess ChrootBackend::spawn(const RootFS &tree, const std::string &cwd,
                                   const std::vector<std::string> &argv, const std::array<int, 3> &streams,
                                   int pid_fd, int env_fd, int block_fd,
                                   const std::vector<std::pair<int, int>> &forwarded) const
{
    const auto mounts = prepare_mounts(tree, runtime);
    const bool block = block_fd >= 0;
    if (argv.size() > 1024 || 5 + block + mounts.size() + forwarded.size() > 220)
        throw std::runtime_error("CHROOT_UNAVAILABLE: launch exceeds mount service limits");
    std::string packet = "FPC1";
    little_endian(packet, mounts.size(), 2);
    little_endian(packet, forwarded.size(), 2);
    little_endian(packet, argv.size(), 2);
    little_endian(packet, block, 2);
    encoded(packet, cwd);
    for (const auto &mount : mounts) {
        little_endian(packet, tree.read_only.count(mount.dest) || tree.remount_read_only.count(mount.dest), 2);
        encoded(packet, mount.dest);
    }
    for (const auto &mapping : forwarded)
        little_endian(packet, mapping.second, 4);
    for (const auto &arg : argv)
        encoded(packet, arg);
    if (packet.size() > max_frame)
        throw std::runtime_error("CHROOT_UNAVAILABLE: mount service request is too large");

    std::vector<Fd> pinned;
    std::vector<int> descriptors(streams.begin(), streams.end());
    descriptors.insert(descriptors.end(), {pid_fd, env_fd});
    if (block)
        descriptors.push_back(block_fd);
    for (const auto &mount : mounts) {
        pinned.push_back(checked_fd(open(mount.source.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW), "pin mount source"));
        descriptors.push_back(pinned.back().get());
    }
    for (const auto &mapping : forwarded)
        descriptors.push_back(mapping.first);
    auto connection = connect_service(endpoint);
    send_packet(connection.get(), packet, descriptors);
    return ChrootProcess(std::move(connection));
}

void ChrootBackend::check(const fs::path &helper, const fs::path &staging) const
{
    {
        auto channel = connect_service(endpoint);
        send_packet(channel.get(), "PING");
        char accepted;
        if (recv(channel.get(), &accepted, 1, 0) != 1 || accepted != 0)
            throw std::runtime_error("CHROOT_UNAVAILABLE: mount service did not accept this UID/GID");
    }
    TempDir directory(staging, "chroot-check-");
    RootFS tree(directory.path, true);
    tree.mount(guest_exec, helper, false, true);
    auto input = checked_fd(open("/dev/null", O_RDONLY | O_CLOEXEC), "open /dev/null");
    auto output = anonymous_file(directory.path);
    auto environment = anonymous_file(directory.path);
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC | O_NONBLOCK) < 0)
        system_error("pipe2 startup check");
    auto read_pid = Fd(pipe[0]);
    auto write_pid = Fd(pipe[1]);
    auto process = spawn(tree, "/", {"/.flatpak-compat-check-missing"},
                         {input.get(), output.get(), output.get()}, write_pid.get(), environment.get(), -1, {});
    write_pid.reset();
    if (!readable(process.descriptor(), 3000))
        throw std::runtime_error("mount service startup check timed out");
    const auto status = process.status();
    char pid[32];
    const auto size = read(read_pid.get(), pid, sizeof(pid));
    int parsed = 0;
    if (status == 127 && size > 1 && pid[size - 1] == '\n') {
        const auto result = std::from_chars(pid, pid + size - 1, parsed);
        if (result.ec == std::errc{} && result.ptr == pid + size - 1 && parsed > 0)
            return;
    }
    std::string detail;
    if (lseek(output.get(), 0, SEEK_SET) >= 0) {
        char log[1024];
        if (const auto count = read(output.get(), log, sizeof(log)); count > 0)
            detail.assign(log, count);
    }
    throw std::runtime_error("guest helper startup check failed (exit " +
                             (status ? std::to_string(*status) : "unknown") + "): " + detail);
}

}
