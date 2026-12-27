#pragma once

#include "native-wire.hh"

#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fpc_gpu { struct Endpoint; }

namespace fpc {

namespace fs = std::filesystem;

inline constexpr const char *guest_exec = "/.flatpak-compat-exec";
std::string guest_path(std::string_view value);
bool covers(std::string_view path, std::string_view prefix);
bool bind_kind(std::string_view kind);
bool fd_bind_kind(std::string_view kind);
bool payload_kind(std::string_view kind);
bool directory_kind(std::string_view kind);
bool app_id(std::string_view value);
bool missing_path(const fs::filesystem_error &error);
void make_directory(const fs::path &path, mode_t mode);
struct TempFile {
    fs::path name;
    Fd fd;
};
TempFile temp_file(const fs::path &directory, std::string_view prefix);
Fd anonymous_file(const fs::path &directory);

class TempDir {
public:
    TempDir(const fs::path &parent, std::string_view prefix);
    TempDir(const TempDir &) = delete;
    ~TempDir();
    const fs::path path;
};

class Sources {
public:
    Sources(const std::vector<fs::path> &allow,
            const std::vector<std::pair<std::string, fs::path>> &mappings,
            const std::vector<fs::path> &installations, bool host_pty, const fs::path &gpu);
    fs::path check(const fs::path &source) const;
    fs::path named(std::string_view source) const;
    fs::path opened(int fd) const;
    void prepare_checkout(const fs::path &source, const std::string &dest) const;

    std::optional<std::pair<fs::path, fs::path>> pty_paths;
    std::string pty_error;
    fs::path android_gpu;
    std::vector<fs::path> gpu_devices;
private:
    std::vector<fs::path> allow_;
    std::vector<std::pair<std::string, fs::path>> mappings_;
    std::vector<fs::path> installations_;
    mutable std::mutex materialize_mutex_;
};

struct Binding {
    std::string dest;
    fs::path source;
    bool private_source;
};

class RootFS {
public:
    RootFS(const fs::path &directory, bool real_mounts);
    std::pair<fs::path, bool> lookup(std::string_view guest) const;
    fs::path real_guest_path(const std::string &guest) const;
    void mount(const std::string &dest, const fs::path &source,
               bool private_source = false, bool read_only = false);
    void apply(json_object *op, const std::vector<Fd> &fds, const Sources &sources);
    void mount_gpu(const Sources &sources);
    void mount_virgl(const fpc_gpu::Endpoint &server, const fs::path &work);

    const fs::path directory;
    const bool real_mounts;
    fs::path root;
    std::vector<Binding> binds;
    std::set<std::string> read_only, remount_read_only, degraded;
private:
    void parents(const std::string &dest, mode_t mode = 0755);
    fs::path stage_dir(mode_t mode) const;
    bool private_root_ = true;
};

}
