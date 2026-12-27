#pragma once
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace fpc_gpu
{
namespace fs = std::filesystem;
inline constexpr char guest_dir[] = "/work/run/virgl";
inline constexpr char guest_socket[] = "/work/run/virgl/vtest";
inline constexpr char probe_name[] = "flatpak-compat-gpu-probe";

// Host paths never become Flatpak arguments. Users must explicitly select a
// socket; do not connect to a guessable default in the global /tmp directory.
struct Endpoint {
    fs::path path;
    dev_t device{};
    ino_t inode{};

    bool inspect(struct stat &st) const
    {
        const auto &name = path.native();
        std::error_code ec;
        return path.is_absolute() && name.size() < sizeof(sockaddr_un::sun_path) &&
               name.find_first_of(":!\n\r") == std::string::npos && !lstat(name.c_str(), &st) &&
               S_ISSOCK(st.st_mode) && st.st_uid == getuid() && !access(name.c_str(), W_OK) &&
               fs::canonical(path, ec) == path && !ec;
    }
    static Endpoint capture(const fs::path &path)
    {
        Endpoint ep{path};
        struct stat st {
        };
        if (!ep.inspect(st))
            return {};
        ep.device = st.st_dev;
        ep.inode = st.st_ino;
        return ep;
    }
    bool available() const
    {
        struct stat st {
        };
        return inspect(st) && device == st.st_dev && inode == st.st_ino;
    }
};

// A separate read-only guest directory is the opt-in signal used by the
// broker. Its placeholder is needed for a nested bind in a prepared chroot.
inline bool stage(fs::path &socket, const fs::path &bin, const fs::path &work)
{
    std::error_code ec;
    if (!socket.is_absolute() || fs::is_symlink(socket, ec))
        return false;
    auto path = fs::canonical(socket, ec);
    if (ec || Endpoint::capture(path).path.empty())
        return false;
    auto probe = bin / probe_name, dir = work / "run/virgl";
    if (!fs::is_regular_file(probe, ec) || access(probe.c_str(), X_OK) || !fs::create_directory(dir, ec))
        return false;
    int fd = open((dir / "vtest").c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0400);
    if (fd < 0)
        return false;
    close(fd);
    if (!fs::copy_file(probe, dir / "probe", ec))
        return false;
    socket = std::move(path);
    return true;
}
} // namespace fpc_gpu
