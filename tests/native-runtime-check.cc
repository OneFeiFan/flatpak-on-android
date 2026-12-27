// Run only under dbus-run-session and Xvfb, with a disposable work directory.
#define main spawn_service_entry
#include "../src/native-spawn.cc"
#undef main
#include <iostream>

namespace
{
constexpr auto editor = "org.example.Editor";
constexpr auto viewer = "org.example.Viewer";
void init(Documents &docs, const fs::path &work)
{
    docs.work = work;
    docs.root = work / "desktop-files";
    fs::create_directories(docs.root);
    fs::create_directories(work / "document-copies" / editor);
    fs::create_directories(work / "document-copies" / viewer);
}
void verify_grants(const fs::path &work)
{
    auto source = work / "desktop-files/会议记录.txt";
    auto other = work / "desktop-files/temporary";
    string id;
    {
        Documents doc;
        init(doc, work);
        save(source, "v1");
        save(other, "private");
        auto edit = doc.export_file(editor, source, true, false, true);
        doc.export_file(viewer, other, false, false);
        id = edit.parent_path().filename();
        check(edit == doc.export_file(editor, source, true, false, true), "Changed ID");
        save(edit, "v2");
        // A desktop may exit before the 275ms writeback timer.
    }
    string value;
    std::ifstream(source) >> value;
    check(value == "v2", "Lost queued save at shutdown");
    fs::remove_all(work / "document-copies");
    {
        Documents doc;
        init(doc, work);
        doc.restore();
        check(doc.grants.size() == 1 && doc.grants.at(id).writable, "Persistent slot not restored");
        auto copy = doc.grants.at(id).copy;
        bool rejected = false;
        try {
            doc.revoke(viewer, id);
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected, "Cross-app revocation");
        save(copy, "queued");
        doc.revoke(editor, id, true);
        check(!doc.grants.at(id).writable && fs::exists(copy) && doc.drafts.empty(), "Write revoke failed");
        doc.revoke(editor, id);
        check(!fs::exists(copy), "Read revoke failed");
        auto bad = doc.export_file(editor, other, false, false, true);
        check(fs::is_regular_file(bad), "Missing read-only export");
    }
    std::ifstream(source) >> value;
    check(value == "v2", "Revoked draft flushed");
    fs::remove_all(work / "document-copies");
    fs::remove(other);
    fs::create_symlink(source, other);
    {
        Documents doc;
        init(doc, work);
        doc.restore();
        check(doc.grants.empty(), "Restored stale symlink");
    }
    fs::remove(other);
    save(other, "replaced");
    {
        Documents doc;
        init(doc, work);
        doc.restore();
        check(doc.grants.empty(), "Restored replaced source");
        auto stale = doc.remembered(editor);
        check(stale.size() == 1, "Stale permission must remain revocable");
        doc.revoke(editor, stale.front());
        check(doc.remembered(editor).empty() && fs::is_empty(doc.records()), "Stale permission retained");
    }
    std::cout << "document_restore_revoke_shutdown_symlink=pass\n";
}
void verify_spawn(GDBusConnection *bus)
{
    const char *keys[] = {"FPC_KEEP_PRIVATE", nullptr};
    Var vars(g_variant_ref_sink(g_variant_new_strv(keys, -1)), g_variant_unref);
    check(unset_options(vars.get()) == Args{"--unset-env=FPC_KEEP_PRIVATE"}, "unset-env");
    bool rejected = false;
    try {
        environment_name("name=value");
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected, "Malformed key accepted");
    auto owner = g_dbus_connection_get_unique_name(bus);
    Spawn service(bus, {});
    std::vector<guint> events;
    auto sub = g_dbus_connection_signal_subscribe(
        bus, owner, name, nullptr, path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *v,
            gpointer data) {
            static_cast<std::vector<guint> *>(data)->push_back(g_variant_get_uint32(at(v, 1).get()));
        },
        &events, nullptr);
    int fd[2];
    check(!pipe2(fd, O_CLOEXEC), "pipe");
    auto rd = std::make_unique<Fd>(fd[0]);
    Fd writer(fd[1]);
    pid_t pid = fork();
    if (!pid)
        _exit(7);
    check(pid > 0, "fork");
    auto instance = fs::path(g_get_user_runtime_dir()) / ".flatpak/12345";
    check(!fs::exists(instance), "Need a dedicated XDG_RUNTIME_DIR");
    save(instance / "bwrapinfo.json", "{\"child-pid\":50123}");
    check(write(writer.n, "12345\n", 6) == 6, "instance ID");
    service.monitor(pid, owner, 64 | 128, std::move(rd));
    for (int n = 0; n < 100 && events.size() < 2; ++n) {
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(10000);
    }
    g_dbus_connection_signal_unsubscribe(bus, sub);
    check(events == std::vector<guint>{50123, 7U << 8} && service.children.empty(), "Wrong process events");
    check(waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD, "Zombie");
    std::cout << "spawn_unset_shared_pid_exit_reap=pass\n";
}
void verify_api(GDBusConnection *bus, const fs::path &work)
{
    constexpr auto iface = "org.freedesktop.portal.Documents";
    auto call = [&](const char *method, GVariant *parameters, int fd = -1, bool deny = false) {
        Obj<GUnixFDList> fds(g_unix_fd_list_new(), g_object_unref);
        if (fd >= 0)
            check(g_unix_fd_list_append(fds.get(), fd, nullptr) == 0, "fd");
        GError *error = nullptr;
        Var v(g_dbus_connection_call_with_unix_fd_list_sync(bus, iface, "/org/freedesktop/portal/documents", iface,
                                                            method, parameters, nullptr, G_DBUS_CALL_FLAGS_NONE,
                                                            3000, fds.get(), nullptr, nullptr, &error),
              g_variant_unref);
        if (deny) {
            check(error && !v && g_dbus_error_is_remote_error(error), "Expected rejection");
            g_error_free(error);
        } else
            success(error);
        return v;
    };
    auto idfile = identity(bus, work / "ids", g_dbus_connection_get_unique_name(bus));
    call("GetMountPoint", nullptr, -1, true);
    save(idfile, editor);
    auto mount = call("GetMountPoint", nullptr);
    check(fs::path(g_variant_get_bytestring(at(mount.get(), 0).get())) == copies(work, editor), "Scoped mount");
    auto source = work / "linux-files/test.txt";
    save(source, "snapshot");
    Fd fd(open(source.c_str(), O_PATH | O_NOFOLLOW));
    call("Add", g_variant_new("(hbb)", 0, false, true), fd.n, true);
    auto result = call("Add", g_variant_new("(hbb)", 0, false, false), fd.n);
    auto id = g_variant_get_string(at(result.get(), 0).get(), nullptr);
    auto copy = copies(work, editor) / id / source.filename();
    check(fs::is_regular_file(copy), "Missing export");
    Fd second(open(copy.c_str(), O_PATH | O_NOFOLLOW));
    auto reuse = call("Add", g_variant_new("(hbb)", 0, true, false), second.n);
    check(!strcmp(id, g_variant_get_string(at(reuse.get(), 0).get(), nullptr)), "Reuse");
    auto from_original = call("Add", g_variant_new("(hbb)", 0, true, false), fd.n);
    check(!strcmp(id, g_variant_get_string(at(from_original.get(), 0).get(), nullptr)), "Reuse by origin");
    save(idfile, viewer);
    call("Delete", g_variant_new("(s)", id), -1, true);
    save(idfile, editor);
    const char *read[] = {"read", nullptr};
    call("RevokePermissions", g_variant_new("(ss^as)", id, viewer, read), -1, true);
    call("RevokePermissions", g_variant_new("(ss^as)", id, editor, read));
    check(!fs::exists(copy) && fs::is_regular_file(source), "Wrong resource removed");
    auto ephemeral = call("Add", g_variant_new("(hbb)", 0, false, false), fd.n);
    call("Delete", g_variant_new("(s)", g_variant_get_string(at(ephemeral.get(), 0).get(), nullptr)));
    std::cout << "document_portal_add_reuse_denied_revoke_delete=pass\n";
}
} // namespace
int main(int argc, char **argv)
try {
    check(argc == 2 && g_getenv("XDG_RUNTIME_DIR"), "Expected disposable work directory");
    fs::path work = argv[1];
    check(work.is_absolute() && fs::is_empty(work / "document-copies") && fs::canonical(work) == work &&
              work.parent_path() == g_get_user_runtime_dir(),
          "Unsafe fixture path");
    Obj<GDBusConnection> bus(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
    check(bool(bus), "Missing isolated D-Bus");
    auto fixture = take(g_dir_make_tmp("fpc-document-tests-XXXXXX", nullptr));
    check(!fixture.empty(), "Missing temporary test directory");
    verify_grants(fixture);
    fs::remove_all(fixture);
    Documents temporary;
    init(temporary, work);
    verify_spawn(bus.get());
    verify_api(bus.get(), work);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
