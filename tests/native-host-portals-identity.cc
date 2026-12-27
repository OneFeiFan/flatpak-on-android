// The broker must remove both the application and proxy records when their
// distinct launches end. No process scheduling or real sessions are involved.
#define main broker_entry
#include "../src/native-broker.cc"
#undef main
#include <iostream>
int main()
try {
    TempDir temp("/tmp", "host-identity-");
    TempDir ids("/tmp", "host-proxy-");
    RootFS tree(temp.path, false);
    auto meta = checked_fd(
        open((tree.root / ".flatpak-info").c_str(), O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0600), "test file");
    write_all(meta.get(), "[Application]\nname=org.example.Simulation\n[Instance]\ninstance-id=3456\n");
    fs::path proxy, app;
    {
        ProxyRecord bus;
        register_identity(bus, ids.path, getpid(), tree, true);
        proxy = bus.identity;
        require(fs::is_regular_file(proxy));
        {
            ProxyRecord guest;
            register_identity(guest, ids.path, getpid(), tree, false);
            app = guest.identity;
            require(fs::is_regular_file(app) && fs::is_regular_file(guest.metadata()));
            require(app.parent_path() == ids.path / "applications" && app.filename() == proxy.filename());
        }
        require(!fs::exists(app) && !fs::exists(app.string() + ".flatpak-info") && fs::exists(proxy));
    }
    require(!fs::exists(proxy) && !fs::exists(proxy.string() + ".flatpak-info"));
    std::cout << "broker_live_identity_cleanup=pass\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
}
