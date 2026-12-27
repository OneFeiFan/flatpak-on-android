// The dry run constructs mount plans only. No device or special permissions required.
#include "../src/native-gpu-stage.hh"
#include "../src/native-policy.hh"
#include "../src/native-rootfs.hh"
#include <iostream>

namespace
{
using namespace desk;
fpc::Fd server(const fs::path &path)
{
    auto s = fpc::checked_fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket");
    auto addr = fpc::unix_address(path);
    check(!bind(s.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) && !listen(s.get(), 2),
          "cannot create private test socket");
    return s;
}
} // namespace

int main(int argc, char **argv)
try {
    using namespace desk;
    using namespace fpc_gpu;
    if (argc == 3 && string(argv[1]) == "--stale") {
        auto closed = server(argv[2]);
        return 0;
    }
    if (argc == 5 && string(argv[1]) == "--stage") {
        fs::path socket = argv[2];
        check(stage(socket, argv[3], argv[4]), "cannot stage selected endpoint");
        return 0;
    }
    check(argc == 2, "Expected path to native binaries");
    const fs::path bin = argv[1];
    fpc::TempDir tmp("/tmp", "fpc-virgl-");
    auto work = tmp.path / "w", channel = work / "run/virgl", profile = work / "installed";
    fs::create_directories(work / "run");
    auto path = tmp.path / "render";
    check(!stage(path, bin, work), "missing socket accepted");
    auto first = server(path);
    auto link = tmp.path / "link";
    fs::create_symlink(path, link);
    check(!stage(link, bin, work), "socket symlink accepted");
    check(!stage(path, work, work), "missing runtime probe accepted");
    check(stage(path, bin, work) && fs::is_regular_file(channel / "probe"), "staging failed");
    const auto ep = Endpoint::capture(path);
    check(ep.available(), "private socket unavailable");
    for (bool real : {false, true}) {
        fpc::TempDir sub(tmp.path, "tree-");
        fpc::RootFS tree(sub.path, real);
        tree.mount_virgl(ep, work);
        check(tree.binds.empty(), "implicit mount");
        tree.mount(guest_dir, channel);
        tree.mount_virgl(ep, work);
        check(tree.binds.size() == 1, "accepted writable marker");
        tree.mount(guest_dir, tmp.path, false, true);
        tree.mount_virgl(ep, work);
        check(tree.binds.size() == 1, "accepted forged marker");
        tree.mount(guest_dir, channel, false, true);
        tree.mount_virgl(ep, work);
        check(tree.binds.size() == 2 && tree.lookup(guest_socket).first == path &&
                  tree.read_only.count(guest_socket),
              "expected a single socket mount");
    }
    fs::rename(path, tmp.path / "original");
    auto second = server(path);
    check(!ep.available(), "socket replacement accepted");
    const string id = "org.example.VirGL";
    auto override = profile / "flatpak/overrides" / id;
    auto mode = [&](const string &settings) {
        save(override, settings);
        Args cmd = {"/usr/bin/flatpak", "run", "--user", "--socket=x11", "--env=LIBGL_ALWAYS_SOFTWARE=1", id};
        return desktop_policy(work, profile, id, cmd);
    };
    check(!mode("[Context]\ndevices=!dri;\n").gpu, "DRI denial ignored");
    check(!mode("[Environment]\nGALLIUM_DRIVER=llvmpipe\n").gpu, "driver override ignored");
    check(!mode("[Environment]\nVTEST_SOCKET_NAME=/explicit\n").gpu, "socket override ignored");
    check(!mode("[Context]\nfilesystems=!" + (channel / "vtest").string() + ";\n").virgl, "path denial ignored");
    check(mode("[Context]\n").virgl, "clear override rejected");
    std::cout << "virgl: stage, socket identity, mount plans, Flatseal policies passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
