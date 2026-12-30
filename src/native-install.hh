#pragma once
#include "native-process.hh"
namespace launch
{
inline const Args session_tools = {"bwrap-shim", "flatpak-compat-broker", "flatpak-compat-desktop",
                                  "flatpak-compat-portal", "flatpak-compat-spawn", "flatpak-compat-host",
                                  "flatpak-compat-media", "guest-exec"};
inline Args runtime_files()
{
    Args files = session_tools;
    append(files, {"flatpak-compat-launch", "flatpak-compat-gpu-probe", "chroot-host",
                   "glycin-compat.so", "qt-tmpfile-compat.so"});
    return files;
}
inline int install(const Path &source, const Path &prefix)
{
    check(getuid() != 0 && getuid() == geteuid(), "install as the application UID");
    check(prefix.is_absolute() && prefix != "/" && prefix.string().find_first_of(" \t\n!:") == string::npos,
          "install requires --prefix=/absolute/private/directory");
    const auto files = runtime_files();
    for (const auto &file : files) {
        auto path = source / file;
        char magic[4] = {};
        check(!fs::is_symlink(path) && executable(path) &&
                  std::ifstream(path, std::ios::binary).read(magic, 4) && !memcmp(magic, "\177ELF", 4),
              "missing or invalid runtime ELF: " + path.string() + "; extract a complete bundle or build native-runtime");
    }
    fs::create_directories(prefix);
    struct stat st {};
    check(fs::canonical(prefix) == prefix && !stat(prefix.c_str(), &st) && st.st_uid == getuid() &&
              !(st.st_mode & 077), "use a private, app-owned canonical installation directory (0700)");
    Path current = prefix / "current";
    Path prior;
    if (fs::symlink_status(current).type() != fs::file_type::not_found) {
        check(fs::is_symlink(current), "refusing to replace an existing current directory or file");
        prior = fs::read_symlink(current);
        check(prior == prior.filename() && prior.string().rfind("runtime.", 0) == 0 &&
                  !fs::is_symlink(prefix / prior) && executable(prefix / prior / "flatpak-compat-launch"),
              "current is not a managed runtime link");
    }
    string name = (prefix / "runtime.XXXXXX").string();
    check(mkdtemp(name.data()), "cannot stage runtime under " + prefix.string());
    Path stage(name);
    try {
        for (const auto &file : files) {
            fs::copy_file(source / file, stage / file);
            fs::permissions(stage / file, fs::perms::owner_all);
        }
        fs::create_symlink(stage.filename(), stage / ".next");
        fs::rename(stage / ".next", current);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(stage, ec);
        throw;
    }
    std::cout << "installed=" << (current / "flatpak-compat-launch").string() << "\n"
              << "runtime=" << name << '\n';
    if (!prior.empty())
        std::cout << "previous=" << (prefix / prior).string() << '\n';
    return 0;
}
} // namespace launch
