// Host utilities run as the application user outside the guest.
#include "native-media.hh"
#include "native-usb-host.hh"
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <fcntl.h>
#include <unistd.h>
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#include <csignal>

namespace
{
namespace fs = std::filesystem;
using std::string;
struct File {
    int n;
    explicit File(int fd) : n(fd)
    {
        if (fd < 0)
            throw std::runtime_error("Cannot open descriptor");
    }
    File(const File &) = delete;
    ~File() { close(n); }
};
void check(bool ok, const string &msg)
{
    if (!ok)
        throw std::runtime_error(msg);
}
void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        auto size = write(fd, p, n);
        if (size < 0 && errno == EINTR)
            continue;
        check(size > 0, "Write failed");
        p += size;
        n -= size;
    }
}
void save(const fs::path &path, const string &s)
{
    File out(open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    send_all(out.n, s.data(), s.size());
}
void resolver(const char *src, const char *dest, int count, char **values)
{
    std::vector<string> servers;
    auto add = [&](const string &v) {
        int family = v.find(':') == string::npos ? AF_INET : AF_INET6;
        unsigned char addr[16]{};
        char buffer[INET6_ADDRSTRLEN];
        if (inet_pton(family, v.c_str(), addr) != 1) {
            check(!count, "Invalid resolver address");
            return;
        }
        if (!count && std::all_of(addr, addr + 16, [](unsigned char c) { return !c; }))
            return;
        check(inet_ntop(family, addr, buffer, sizeof(buffer)), "Invalid DNS server");
        if (servers.size() < 3 && std::find(servers.begin(), servers.end(), buffer) == servers.end())
            servers.emplace_back(buffer);
    };
    if (count)
        for (int i = 0; i < count; ++i)
            add(values[i]);
    else {
        std::ifstream file(src);
        string line, key, address;
        while (std::getline(file, line)) {
            std::istringstream fields(line);
            if (fields >> key >> address && key == "nameserver")
                add(address);
        }
    }
    string result;
    for (auto &server : servers)
        result += "nameserver " + server + "\n";
    save(dest, result);
    std::cout << "dns_source="
              << (servers.empty() ? "none"
                  : count         ? "explicit"
                                  : "termux")
              << " dns_server_count=" << servers.size() << '\n';
}
void ca(const fs::path &dest)
{
    string prefix = getenv("PREFIX") ? getenv("PREFIX") : "/usr";
    std::vector<fs::path> files = {prefix + "/etc/tls/cert.pem", prefix + "/etc/ssl/certs/ca-certificates.crt",
                                   "/etc/ssl/certs/ca-certificates.crt"};
    if (getenv("SSL_CERT_FILE"))
        files.insert(files.begin(), getenv("SSL_CERT_FILE"));
    for (auto &p : files)
        if (fs::is_regular_file(p) && fs::file_size(p)) {
            fs::copy_file(p, dest);
            std::cout << "ca_source=termux\n";
            return;
        }
    string bundle;
    std::set<string> unique;
    for (auto &dir : {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"})
        if (fs::is_directory(dir)) {
            for (auto &item : fs::directory_iterator(dir)) {
                auto name = item.path().filename().string();
                if (name.size() < 10 || name[8] != '.' ||
                    name.substr(0, 8).find_first_not_of("0123456789abcdef") != string::npos ||
                    name.substr(9).find_first_not_of("0123456789") != string::npos || !item.is_regular_file())
                    continue;
                std::ifstream in(item.path());
                string cert((std::istreambuf_iterator<char>(in)), {});
                if (cert.find("-----BEGIN CERTIFICATE-----") != string::npos && unique.insert(cert).second)
                    bundle += cert + "\n";
            }
            if (!bundle.empty())
                break;
        }
    if (!bundle.empty())
        save(dest, bundle);
    std::cout << "ca_source=" << (bundle.empty() ? "none" : "android") << '\n';
}
void graphics(const fs::path &file, const fs::path &dest)
{
    utsname u{};
    check(!uname(&u) && string(u.machine) == "aarch64", "Expected an arm64 host");
    for (auto path : {"/dev/kgsl-3d0", "/dev/dma_heap/system"}) {
        File fd(open(path, (string(path) == "/dev/kgsl-3d0" ? O_RDWR : O_RDONLY) | O_CLOEXEC));
        struct stat st {
        };
        check(!fstat(fd.n, &st) && S_ISCHR(st.st_mode), "Graphics node unavailable");
    }
    check(!fs::exists(dest), "GPU directory exists");
    string tmp = dest.parent_path() / ".gpu-XXXXXX";
    check(mkdtemp(tmp.data()), "Cannot create graphics directory");
    try {
        std::set<string> required = {"probe",
                                     "egl.json",
                                     "vulkan.json",
                                     "lib/libEGL_mesa.so.0",
                                     "lib/libGLX_mesa.so.0",
                                     "lib/libvulkan_freedreno.so",
                                     "lib/dri/kgsl_dri.so"};
        std::unique_ptr<archive, decltype(&archive_read_free)> ar(archive_read_new(), archive_read_free);
        archive_read_support_filter_gzip(ar.get());
        archive_read_support_format_tar(ar.get());
        check(archive_read_open_filename(ar.get(), file.c_str(), 65536) == ARCHIVE_OK,
              "Cannot read graphics bundle");
        archive_entry *ent = nullptr;
        int rc;
        size_t total = 0;
        while ((rc = archive_read_next_header(ar.get(), &ent)) == ARCHIVE_OK) {
            fs::path name = archive_entry_pathname(ent);
            check(!name.is_absolute() && name == name.lexically_normal() && name != "" && *name.begin() != ".." &&
                      (required.count(name) || *name.begin() == "lib") && !archive_entry_hardlink(ent) &&
                      archive_entry_filetype(ent) == AE_IFREG,
                  "Unexpected graphics file");
            auto to = tmp / name;
            fs::create_directories(to.parent_path());
            File out(open(to.c_str(), O_CREAT | O_EXCL | O_CLOEXEC | O_WRONLY, name == "probe" ? 0700 : 0600));
            char buffer[65536];
            for (;;) {
                auto n = archive_read_data(ar.get(), buffer, sizeof(buffer));
                if (!n)
                    break;
                check(n > 0 && (total += n) <= 512 * 1024 * 1024, "Graphics bundle exceeds limit or is damaged");
                send_all(out.n, buffer, n);
            }
            required.erase(name);
        }
        check(rc == ARCHIVE_EOF && required.empty(), "Missing graphics files");
        fs::rename(tmp, dest);
    } catch (...) {
        fs::remove_all(tmp);
        throw;
    }
}
void media(const fs::path &pairing, string method, const fs::path &dest)
{
    companion::Connection peer(pairing, method);
    int w = peer.first, h = peer.second;
    if (method == "status") {
        std::cout << w << ' ' << h << ' ' << peer.power << '\n';
        return;
    }
    if (method == "camera") {
        check(w > 0 && h > 0 && w <= 640 && h <= 480, "Unsupported frame size");
        save(dest / "frame.size", std::to_string(w) + "x" + std::to_string(h));
        string buf(w * h * 4, 0);
        for (;;) {
            peer.read_all(buf.data(), buf.size());
            save(dest / "next.bgrx", buf);
            fs::rename(dest / "next.bgrx", dest / "frame.bgrx");
        }
    }
    check(method == "microphone" && w == 48000 && h == 1, "Unsupported microphone format");
    File fifo(open(dest.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
    using Clock = std::chrono::steady_clock;
    auto tick = Clock::now();
    for (;;) {
        char buf[1920];
        peer.read_all(buf, sizeof(buf));
        std::this_thread::sleep_until(tick);
        send_all(fifo.n, buf, sizeof(buf));
        tick = Clock::now() + std::chrono::milliseconds(20);
    }
}
} // namespace
int main(int argc, char **argv)
try {
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && string(argv[1]) == "usb-bridge")
        return usbhost::serve(argc, argv);
    if (argc >= 4 && string(argv[1]) == "dns")
        resolver(argv[2], argv[3], argc - 4, argv + 4);
    else if (argc == 3 && string(argv[1]) == "ca")
        ca(argv[2]);
    else if (argc == 4 && string(argv[1]) == "gpu")
        graphics(argv[2], argv[3]);
    else if ((argc == 4 && string(argv[3]) == "status") ||
             (argc == 5 && (string(argv[3]) == "camera" || string(argv[3]) == "microphone")))
        media(argv[2], argv[3], argc == 5 ? argv[4] : "");
    else
        throw std::runtime_error("Expected dns, ca, gpu or media arguments");
    return 0;
} catch (const std::exception &e) {
    std::cerr << "flatpak-compat-host: " << e.what() << '\n';
    return 1;
}
