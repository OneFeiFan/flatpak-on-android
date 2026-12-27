// Validate the actual parser, Broker request, staging and guest exec without
// requiring a second PRoot or a privileged Linux namespace.
#define main shim_entry
#include "../src/bwrap-shim.cc"
#undef main
#define main broker_entry
#include "../src/native-broker.cc"
#undef main

namespace
{
Json parse_line(std::vector<std::string> args)
{
    args.insert(args.begin(), "bwrap");
    auto words = pointers(args);
    return Arguments(static_cast<int>(args.size()), words.data()).parse();
}
void denied_option(std::vector<std::string> args)
{
    try {
        parse_line(std::move(args));
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("invalid option accepted");
}
} // namespace
int main(int argc, char **argv)
try {
    require(argc == 2);
    TempDir temp("/tmp", "fpc-runtime-");
    TempDir host("/tmp", "fpc-input-");
    // The command runner may pass a PTY side channel. It does not belong
    // to this synthetic request.
    for (auto &entry : fs::directory_iterator("/proc/self/fd")) {
        auto n = std::stoi(entry.path().filename().string());
        if (n >= 3)
            fcntl(n, F_SETFD, FD_CLOEXEC);
    }
    std::vector<Fd> fds;
    for (int fd = 0; fd < 3; ++fd)
        fds.emplace_back(fcntl(fd, F_DUPFD_CLOEXEC, 3));
    auto frame = parse_line({"--size",    "65536",        "--perms",
                             "0700",      "--tmpfs",      "/private",
                             "--dir",     "/private/sub", "--chmod",
                             "0750",      "/private/sub", "--argv0",
                             "run alias", "--clearenv",   "--setenv",
                             "FPC",       "guest",        "--",
                             "/bin/sh",   "-c",           "test \"$0\" = 'run alias' && test \"$FPC\" = guest"});
    auto request = parse_request(frame.get(), fds);
    require(request.degraded.count("tmpfs size limit unavailable"));
    require(request.argv.front() == "/bin/sh");
    Sources sources({host.path}, {}, {}, false, {});
    RootFS tree(temp.path, false);
    each(request.ops, [&](auto *op) { tree.apply(op, fds, sources); });
    struct stat st {
    };
    require(!stat(tree.lookup("/private/sub").first.c_str(), &st) && (st.st_mode & 0777) == 0750);
    tree.mount("/host", host.path);
    fs::create_directory_symlink(host.path, tree.root / "link");
    for (auto dest : {"/host", "/link"}) {
        auto change = parse_line({"--chmod", "0777", dest, "--", "test"});
        auto parsed = parse_request(change.get(), fds);
        bool blocked = false;
        try {
            each(parsed.ops, [&](auto *op) { tree.apply(op, fds, sources); });
        } catch (const std::exception &) {
            blocked = true;
        }
        require(blocked && !stat(host.path.c_str(), &st) && (st.st_mode & 0777) == 0700);
    }
    denied_option({"--size", "0", "--tmpfs", "/a", "test"});
    denied_option({"--size", "100", "--dir", "/a", "test"});
    denied_option({"--perms", "0755", "--chmod", "0600", "/a", "test"});
    denied_option({"--chmod", "4755", "/a", "test"});
    std::cout << "bwrap_size_chmod_private_and_denied=pass\n";
    auto fd = anonymous_file(temp.path);
    write_all(fd.get(), request.environment);
    require(lseek(fd.get(), 0, SEEK_SET) == 0 && !fcntl(fd.get(), F_SETFD, 0));
    int channel[2];
    require(pipe(channel) == 0);
    auto child = fork();
    if (!child) {
        close(channel[0]);
        std::vector<std::string> command{argv[1], std::to_string(channel[1]), "-1", std::to_string(fd.get())};
        command.insert(command.end(), request.argv.begin(), request.argv.end());
        auto words = pointers(command);
        execv(words[0], words.data());
        _exit(126);
    }
    require(child > 0);
    close(channel[1]);
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(channel[0]);
    std::cout << "bwrap_guest_argv0_and_env=pass\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
