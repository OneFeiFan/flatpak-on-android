#include "../src/native-session.hh"

using namespace launch;
template <class F> void reject(F action)
{
    try {
        action();
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("unsafe input accepted");
}
int main(int argc, char **argv)
try {
    check(argc == 2, "test directory required");
    umask(077);
    Path root = argv[1], dir = root / "work", state = root / "state";
    fs::create_directory(dir);
    fs::create_directory(state);
    write(state / "keep", "persistent");
    for (auto display : {":0", ":0.0", "unix:0.1", "unix/:00.1"})
        check(x_socket(display) == "/tmp/.X11-unix/X0", "wrong display socket");
    check(local_display(":12.3") == ":12.3" && x_socket(":12.3").filename() == "X12", "multi-screen X11");
    for (auto bad : {"", ":", ":0.", "host:0", ":1.2.3", ":1/1", ":.1", ":90000"})
        reject([&] { local_display(bad); });
    check(opener({"/usr/bin/gio", "open", "text.txt"}) && opener({"/usr/bin/xdg-open", "a"}) &&
              !opener({"/usr/bin/gio", "mime"}) && !opener({"/usr/bin/flatpak", "run"}), "opener policy");

    // Reproduce the two files retained on a normal v0.1.1 exit.
    for (auto kind : {"system", "session"})
        write(dir / (string(kind) + ".conf"), bus_config(dir, kind));
    for (int i = 0; i != 2; ++i) {
        PreparedWork work;
        work.acquire(dir, state);
        reject([&] { PreparedWork().acquire(dir, root / "other"); });
        fs::create_directory(dir / "run");
        fs::create_directory_symlink(state, dir / "config");
        for (auto kind : {"system", "session"}) {
            auto conf = dir / (string(kind) + ".conf");
            write(conf, bus_config(dir, kind));
            Process server;
            server.start({"dbus-daemon", "--nofork", "--nopidfile", "--config-file=" + conf.string()});
            wait_socket(server, dir / "run" / (string(kind) + "-bus"));
            server.stop();
        }
        work.clean();
        check(fs::is_empty(dir) && read(state / "keep") == "persistent", "restart left residue or lost state");
    }
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        PreparedWork abandoned;
        abandoned.acquire(dir, state);
        fs::create_directory_symlink(state, dir / "config");
        fs::create_directory(dir / "run");
        raise(SIGKILL);
        _exit(1);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status), "interruption fixture");
    reject([&] { PreparedWork().acquire(dir, root / "other"); });
    PreparedWork().acquire(dir, state, true);
    check(fs::is_symlink(dir / "config"), "inspection changed work");
    {
        Process live;
        write(dir / "session.conf", bus_config(dir, "session"));
        live.start({"dbus-daemon", "--nofork", "--nopidfile", "--config-file=" + (dir / "session.conf").string()});
        wait_socket(live, dir / "run/session-bus");
        reject([&] { PreparedWork().acquire(dir, state); });
        live.stop();
        PreparedWork recovered;
        recovered.acquire(dir, state);
        check(!fs::exists(dir / "config") && read(state / "keep") == "persistent", "bad recovery");
        recovered.clean();
    }
    write(dir / "session.conf", "foreign");
    reject([&] { PreparedWork().acquire(dir, state); });
    check(read(dir / "session.conf") == "foreign", "foreign file removed");
    fs::create_directory_symlink(dir, root / "alias");
    reject([&] { PreparedWork().acquire(root / "alias", state); });
    std::cout << "display_opener_restart_recovery_preservation=pass\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
