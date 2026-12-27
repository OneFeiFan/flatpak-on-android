#pragma once
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

// One pre-authorized usbfs descriptor, one app, one desktop. No device
// discovery, path-based device opening or Android permission acquisition.
namespace usbhost
{
namespace fs = std::filesystem;
inline void require(bool ok)
{
    if (!ok)
        throw std::runtime_error("Invalid or unauthorized USB bridge");
}
struct Fd {
    int n;
    explicit Fd(int value) : n(value) { require(n >= 0); }
    ~Fd() { close(n); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
};
inline int number(const std::string &text)
{
    int value = 0;
    auto end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value);
    require(parsed.ec == std::errc{} && parsed.ptr == end && value > 0);
    return value;
}
inline bool valid_app(const std::string &app)
{
    return app.size() < 256 && !app.empty() && app.front() != '.' && app.back() != '.' &&
           app.find("..") == app.npos && app.find('.') != app.rfind('.') &&
           app.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") == app.npos;
}
inline bool descendant(pid_t peer, pid_t launcher)
{
    for (int level = 0; level < 24 && peer > 1; ++level) {
        if (peer == launcher)
            return level > 0;
        std::ifstream input("/proc/" + std::to_string(peer) + "/stat");
        std::string line;
        std::getline(input, line);
        auto pos = line.rfind(") ");
        char state;
        if (pos == line.npos || !(std::istringstream(line.substr(pos + 2)) >> state >> peer))
            break;
    }
    return false;
}
inline bool authorized(int sock, pid_t launcher)
{
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &peer, &size) || size != sizeof(peer) || peer.uid != getuid() ||
        !descendant(peer.pid, launcher))
        return false;
    // Never accept a sibling command from the shell before it has exec'd
    // the launcher. The guest loader can differ between PRoot and Chroot.
    std::error_code ec;
    auto binary = fs::read_symlink("/proc/" + std::to_string(launcher) + "/exe", ec);
    std::ifstream cmd("/proc/" + std::to_string(peer.pid) + "/cmdline");
    std::string program;
    std::getline(cmd, program, '\0');
    return !ec && binary.filename() == "flatpak-compat-launch" &&
           fs::path(program).filename() == "flatpak-compat-portal";
}
inline std::string describe(int fd, const std::string &app)
{
    int flags = fcntl(fd, F_GETFL);
    struct stat st {
    };
    require(flags >= 0 && !(flags & O_PATH) &&
            ((flags & O_ACCMODE) == O_RDONLY || (flags & O_ACCMODE) == O_RDWR) && !fstat(fd, &st) &&
            S_ISCHR(st.st_mode) && major(st.st_rdev) == 189);
    // USB device descriptor, not a control transfer. The Android host must
    // already own this exact FD. Do not reopen it with different rights.
    uint8_t d[18]{};
    require(pread(fd, d, sizeof d, 0) == sizeof d && d[0] == sizeof d && d[1] == 1);
    auto hex = [](unsigned value, int width) {
        std::string str(width, '0');
        for (int i = width - 1; i >= 0; --i, value >>= 4)
            str[i] = "0123456789abcdef"[value & 15];
        return str;
    };
    return "FPC-USB-1 " + app + " " + hex(d[8] | unsigned(d[9]) << 8, 4) + " " +
           hex(d[10] | unsigned(d[11]) << 8, 4) + " " + hex(d[4], 2) + " " + hex(d[5], 2) + " " +
           ((flags & O_ACCMODE) == O_RDWR ? "W " : "R ") + std::to_string(st.st_dev) + " " +
           std::to_string(st.st_ino) + " " + std::to_string(st.st_rdev);
}
inline void deliver(int socket, int fd, char mode)
{
    int flags = fcntl(fd, F_GETFL);
    require(flags >= 0 && !(flags & O_PATH) &&
            ((mode == 'R' && (flags & O_ACCMODE) == O_RDONLY) || (mode == 'W' && (flags & O_ACCMODE) == O_RDWR)));
    alignas(cmsghdr) unsigned char cbuf[CMSG_SPACE(sizeof(int))]{};
    iovec data{&mode, 1};
    msghdr msg{};
    msg.msg_iov = &data;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    auto *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof fd);
    require(sendmsg(socket, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == 1);
}
struct SocketName {
    fs::path path;
    struct stat created {
    };
    ~SocketName()
    {
        struct stat current {
        };
        if (!lstat(path.c_str(), &current) && current.st_dev == created.st_dev && current.st_ino == created.st_ino)
            unlink(path.c_str());
    }
};
inline int serve(int argc, char **argv)
{
    if (argc != 6)
        throw std::runtime_error("usb-bridge SOCKET APP_ID AUTHORIZED_FD LAUNCHER_PID");
    const fs::path path = argv[2];
    const std::string app = argv[3];
    int usb = number(argv[4]);
    pid_t launcher = number(argv[5]);
    require(getuid() != 0 && getuid() == geteuid() && usb >= 3 && launcher > 1 && getppid() == launcher &&
            valid_app(app) && path.is_absolute() && !path.filename().empty() && path == path.lexically_normal() &&
            fs::canonical(path.parent_path()) == path.parent_path());
    struct stat dir {
    };
    require(!stat(path.parent_path().c_str(), &dir) && S_ISDIR(dir.st_mode) && dir.st_uid == getuid() &&
            !(dir.st_mode & 0077));
    const auto hello = describe(usb, app);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    require(path.string().size() < sizeof addr.sun_path);
    memcpy(addr.sun_path, path.c_str(), path.string().size() + 1);
    Fd listener(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    umask(0077);
    require(!bind(listener.n, reinterpret_cast<sockaddr *>(&addr), sizeof addr));
    SocketName bound{path};
    require(!lstat(path.c_str(), &bound.created) && !chmod(path.c_str(), 0600) && !listen(listener.n, 1));
    pollfd ready{listener.n, POLLIN, 0};
    require(poll(&ready, 1, 120000) == 1 && (ready.revents & POLLIN));
    Fd peer(accept4(listener.n, nullptr, nullptr, SOCK_CLOEXEC));
    require(getppid() == launcher && authorized(peer.n, launcher));
    require(send(peer.n, hello.data(), hello.size(), MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(hello.size()));
    for (;;) {
        pollfd events[] = {{peer.n, POLLIN, 0}, {usb, 0, 0}};
        int rc = poll(events, 2, 1000);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0 || events[1].revents || (events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            getppid() != launcher)
            return 0;
        if (!(events[0].revents & POLLIN))
            continue;
        char mode;
        if (recv(peer.n, &mode, 1, MSG_TRUNC) != 1)
            return 0;
        require(describe(usb, app) == hello);
        deliver(peer.n, usb, mode);
    }
}
} // namespace usbhost
