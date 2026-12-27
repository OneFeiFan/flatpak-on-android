/* The host starts this service as root for one ordinary user's desktop session. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#ifndef OPEN_TREE_CLONE
#include <linux/mount.h>
#endif
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_PACKET (128 * 1024)
#define MAX_FDS 220
#define MAX_ARGS 1024
#define MAX_WORKERS 64
#define READ_ONLY 1
#define WORK_MOUNT "mount"
#define WORK_ROOT WORK_MOUNT "/root"

static volatile sig_atomic_t stopping;

struct input {
    unsigned char data[MAX_PACKET];
    size_t next, length, fd_count;
    int fds[MAX_FDS];
};

struct binding {
    char *target;
    unsigned flags;
};

struct launch {
    unsigned mounts, forwards, argc, blocked;
    struct binding binds[MAX_FDS];
    unsigned targets[MAX_FDS];
    char *args[MAX_ARGS];
    char *cwd;
};

static _Noreturn void fail(const char *operation)
{
    perror(operation);
    _exit(125);
}

static unsigned parse_id(const char *text)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || *text < '0' || *text > '9' || *end || value == 0 || value >= UINT32_MAX) {
        fputs("Expected a non-root numeric UID or GID\n", stderr);
        exit(2);
    }
    return (unsigned)value;
}

static void stop(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static void close_fds(const struct input *input)
{
    for (size_t i = 0; i < input->fd_count; ++i)
        close(input->fds[i]);
}

static int receive(int channel, struct input *input)
{
    union {
        struct cmsghdr header;
        char bytes[CMSG_SPACE(sizeof(input->fds))];
    } control;
    struct iovec buffer = { .iov_base = input->data, .iov_len = sizeof(input->data) };
    struct msghdr message = {
        .msg_iov = &buffer, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    struct timeval timeout = { .tv_sec = 10 };
    if (setsockopt(channel, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
        return -1;
    ssize_t length;
    do {
        length = recvmsg(channel, &message, MSG_CMSG_CLOEXEC);
    } while (length < 0 && errno == EINTR && !stopping);
    if (length <= 0)
        return -1;
    input->length = (size_t)length;
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS)
            continue;
        size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        if (count > MAX_FDS - input->fd_count)
            return -1;
        memcpy(input->fds + input->fd_count, CMSG_DATA(header), count * sizeof(int));
        input->fd_count += count;
    }
    return (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ? -1 : 0;
}

static unsigned number(struct input *input, unsigned bytes)
{
    if (bytes > input->length - input->next) {
        errno = EPROTO;
        fail("short chroot launch request");
    }
    unsigned value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= (unsigned)input->data[input->next++] << (8 * i);
    return value;
}

static char *string(struct input *input)
{
    unsigned length = number(input, 2);
    const unsigned char *bytes = input->data + input->next;
    if (length > input->length - input->next || memchr(bytes, '\0', length)) {
        errno = EPROTO;
        fail("invalid chroot launch string");
    }
    input->next += length;
    char *value = strndup((const char *)bytes, length);
    if (!value)
        fail("allocate chroot launch string");
    return value;
}

static int absolute_path(const char *path)
{
    if (path[0] != '/' || strlen(path) >= PATH_MAX)
        return 0;
    for (const char *component = path + 1; *component;) {
        size_t length = strcspn(component, "/");
        if (!length || (length == 1 && component[0] == '.') ||
            (length == 2 && component[0] == '.' && component[1] == '.'))
            return 0;
        component += length;
        if (*component && !*++component)
            return 0;
    }
    return 1;
}

static int parse(struct input *input, struct launch *request)
{
    if (input->length < 12 || memcmp(input->data, "FPC1", 4))
        return -1;
    input->next = 4;
    request->mounts = number(input, 2);
    request->forwards = number(input, 2);
    request->argc = number(input, 2);
    request->blocked = number(input, 2);
    if (!request->mounts || request->mounts > MAX_FDS || request->forwards > MAX_FDS ||
        !request->argc || request->argc > MAX_ARGS || request->blocked > 1 ||
        input->fd_count != 5 + request->blocked + request->mounts + request->forwards)
        return -1;
    request->cwd = string(input);
    if (!absolute_path(request->cwd))
        return -1;
    for (unsigned i = 0; i < request->mounts; ++i) {
        struct binding *bind = &request->binds[i];
        bind->flags = number(input, 2);
        bind->target = string(input);
        if (bind->flags & ~READ_ONLY || !absolute_path(bind->target) ||
            ((i == 0) != (strcmp(bind->target, "/") == 0)))
            return -1;
    }
    for (unsigned i = 0; i < request->forwards; ++i) {
        request->targets[i] = number(input, 4);
        if (request->targets[i] < 3 || request->targets[i] > INT_MAX)
            return -1;
    }
    for (unsigned i = 0; i < request->argc; ++i)
        request->args[i] = string(input);
    unsigned start = 5 + request->blocked;
    for (size_t i = 0; i < input->fd_count; ++i) {
        if (i >= start && i < start + request->mounts)
            continue;
        struct stat attrs;
        if (fstat(input->fds[i], &attrs) < 0 || S_ISDIR(attrs.st_mode))
            return -1;
    }
    return input->next == input->length && *request->args[0] ? 0 : -1;
}

static void private_mounts(void)
{
    if (unshare(CLONE_NEWNS) < 0)
        fail("unshare(CLONE_NEWNS)");
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
        fail("disable mount propagation (MS_REC | MS_PRIVATE)");
    if (mount("tmpfs", WORK_MOUNT, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700,size=1048576") < 0 ||
        mkdir(WORK_ROOT, 0700) < 0)
        fail("open private mount workspace");
}

static int target_fd(int root, const char *path)
{
    struct open_how how = {
        .flags = O_PATH | O_CLOEXEC,
        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS,
    };
    return (int)syscall(SYS_openat2, root, path, &how, sizeof(how));
}

static int safe_device(dev_t id)
{
    unsigned maj = major(id), min = minor(id);
    return (maj == 1 && (min == 3 || min == 5 || (7 <= min && min <= 9))) ||
           (maj == 5 && (min == 0 || min == 2));
}

static _Noreturn void mount_error(const struct binding *bind, const char *operation)
{
    int error = errno;
    dprintf(STDERR_FILENO, "%s: ", bind->target);
    errno = error;
    fail(operation);
}

static int reopen_source(int descriptor, const struct stat *original, const struct binding *bind)
{
    // The received reference belongs to the sender's mount namespace. Resolve
    // its name in the private copy, then require the same object and ownership.
    char link[64], path[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", descriptor);
    ssize_t length = readlink(link, path, sizeof(path) - 1);
    if (length < 0 || length == (ssize_t)sizeof(path) - 1)
        mount_error(bind, "read mount source name");
    path[length] = '\0';
    if (!absolute_path(path)) {
        errno = ESTALE;
        mount_error(bind, "mount source is not visible in the host namespace");
    }
    int fd = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    struct stat reopened;
    if (fd < 0 || fstat(fd, &reopened) < 0)
        mount_error(bind, "reopen mount source in private namespace");
    if (original->st_dev != reopened.st_dev || original->st_ino != reopened.st_ino ||
        original->st_mode != reopened.st_mode || original->st_uid != reopened.st_uid ||
        original->st_gid != reopened.st_gid || original->st_rdev != reopened.st_rdev) {
        errno = ESTALE;
        mount_error(bind, "mount source changed during setup");
    }
    return fd;
}

static void attach_mount(int source, int target, const struct binding *bind)
{
    struct stat attrs;
    struct statfs fs;
    if (fstat(source, &attrs) < 0 || fstatfs(source, &fs) < 0)
        mount_error(bind, "inspect mount source descriptor");
    int device = S_ISCHR(attrs.st_mode) && safe_device(attrs.st_rdev);
    int pty = S_ISDIR(attrs.st_mode) && fs.f_type == DEVPTS_SUPER_MAGIC && strcmp(bind->target, "/dev/pts") == 0;
    if (!(device || S_ISDIR(attrs.st_mode) || S_ISREG(attrs.st_mode) || S_ISSOCK(attrs.st_mode) || S_ISFIFO(attrs.st_mode))) {
        errno = EPERM;
        mount_error(bind, "unsupported mount source type");
    }
    unsigned recurse = S_ISDIR(attrs.st_mode) ? AT_RECURSIVE : 0;
    unsigned clone = AT_EMPTY_PATH | OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | recurse;
    int detached = (int)syscall(SYS_open_tree, source, "", clone);
    if (detached < 0 && errno == EINVAL) {
        int local = reopen_source(source, &attrs, bind);
        detached = (int)syscall(SYS_open_tree, local, "", clone);
        int error = errno;
        close(local);
        errno = error;
    }
    if (detached < 0)
        mount_error(bind, "clone bind mount (open_tree)");
    struct mount_attr policy = { .attr_set = MOUNT_ATTR_NOSUID };
    if ((!device && !pty) || (fs.f_flags & ST_NODEV))
        policy.attr_set |= MOUNT_ATTR_NODEV;
    if ((bind->flags & READ_ONLY) || (fs.f_flags & ST_RDONLY))
        policy.attr_set |= MOUNT_ATTR_RDONLY;
    if ((fs.f_flags & ST_NOEXEC) || fs.f_type == PROC_SUPER_MAGIC || fs.f_type == SYSFS_MAGIC || device || pty)
        policy.attr_set |= MOUNT_ATTR_NOEXEC;
    if (syscall(SYS_mount_setattr, detached, "", AT_EMPTY_PATH | recurse, &policy, sizeof(policy)) < 0)
        mount_error(bind, "apply bind mount attributes (mount_setattr)");
    if (syscall(SYS_move_mount, detached, "", target, "", MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) < 0)
        mount_error(bind, "attach private bind mount (move_mount)");
    close(detached);
}

static void drop_privileges(uid_t uid, gid_t gid);

static void probe(uid_t uid, gid_t gid)
{
    private_mounts();
    if (mkdir(WORK_MOUNT "/source", 0700) < 0 || chmod(WORK_MOUNT "/source", 0755) < 0)
        fail("create probe source");
    int marker = open(WORK_MOUNT "/source/marker", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (marker < 0 || fchown(marker, uid, gid) < 0 || write(marker, "x", 1) != 1)
        fail("create read-only probe marker");
    close(marker);
    int source = open(WORK_MOUNT "/source", O_PATH | O_DIRECTORY | O_CLOEXEC);
    int target = target_fd(AT_FDCWD, WORK_ROOT);
    if (source < 0 || target < 0)
        fail("pin probe mount descriptors (openat2)");
    const struct binding root = { .target = "/", .flags = READ_ONLY };
    attach_mount(source, target, &root);
    close(source);
    close(target);
    if (chroot(WORK_ROOT) < 0 || chdir("/") < 0)
        fail("probe chroot");
    drop_privileges(uid, gid);
    if (getuid() != uid || getgid() != gid) {
        errno = EPERM;
        fail("verify probe UID and GID");
    }
    char contents;
    marker = open("/marker", O_RDONLY | O_CLOEXEC);
    if (marker < 0 || read(marker, &contents, 1) != 1 || contents != 'x')
        fail("read mounted probe marker as the application UID");
    close(marker);
    marker = open("/marker", O_WRONLY | O_CLOEXEC);
    if (marker >= 0 || errno != EROFS) {
        if (marker >= 0) {
            close(marker);
            errno = EIO;
        }
        fail("verify read-only bind as the application UID");
    }
    _exit(0);
}

static void watch_parent(pid_t parent, int signal_number)
{
    if (prctl(PR_SET_PDEATHSIG, signal_number) < 0 || getppid() != parent)
        _exit(125);
}

static void drop_privileges(uid_t uid, gid_t gid)
{
    for (unsigned cap = 0; cap < 64; ++cap)
        if (prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) < 0 && errno != EINVAL)
            fail("drop capability bounding set");
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 || prctl(PR_SET_KEEPCAPS, 0, 0, 0, 0) < 0 ||
        setgroups(0, NULL) < 0 || setresgid(gid, gid, gid) < 0 || setresuid(uid, uid, uid) < 0)
        fail("drop chroot launcher privileges");
    struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct capabilities[2] = {{0}};
    if (syscall(SYS_capset, &header, capabilities) < 0)
        fail("clear chroot launcher capabilities");
}

static char *decimal(char storage[16], int number_value)
{
    snprintf(storage, 16, "%d", number_value);
    return storage;
}

static void enter(const struct input *input, const struct launch *request, uid_t uid, gid_t gid, pid_t parent)
{
    watch_parent(parent, SIGKILL);
    if (setsid() < 0)
        fail("create application process group");
    for (int fd = 0; fd < 3; ++fd) {
        if (dup2(input->fds[fd], fd) < 0)
            fail("connect application streams");
        close(input->fds[fd]);
    }
    private_mounts();
    int target = open(WORK_ROOT, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (target < 0)
        fail("pin application mount root");
    unsigned mount_slot = 5 + request->blocked;
    attach_mount(input->fds[mount_slot], target, &request->binds[0]);
    close(target);
    close(input->fds[mount_slot]);
    int root = open(WORK_ROOT, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        fail("open application mount root");
    for (unsigned i = 1; i < request->mounts; ++i) {
        const struct binding *bind = &request->binds[i];
        target = target_fd(root, bind->target);
        if (target < 0) {
            dprintf(STDERR_FILENO, "Mount target %s: ", bind->target);
            fail("pin guest mount target");
        }
        attach_mount(input->fds[mount_slot + i], target, bind);
        close(target);
        close(input->fds[mount_slot + i]);
    }
    if (fchdir(root) < 0 || chroot(".") < 0 || chdir("/") < 0)
        fail("enter application chroot");
    close(root);
    drop_privileges(uid, gid);
    watch_parent(parent, SIGKILL);
    if (chdir(request->cwd) < 0)
        fail("enter application working directory");
    for (size_t i = 3; i < input->fd_count; ++i) {
        if (i >= mount_slot && i < mount_slot + request->mounts)
            continue;
        if (fcntl(input->fds[i], F_SETFD, 0) < 0)
            fail("forward application descriptor");
    }
    char *argv[MAX_ARGS + 2 * MAX_FDS + 7];
    char numbers[2 * MAX_FDS + 4][16];
    unsigned arg = 0, n = 0;
    argv[arg++] = "/.flatpak-compat-exec";
    if (request->forwards) {
        argv[arg++] = "--forward-fds";
        argv[arg++] = decimal(numbers[n++], (int)request->forwards);
        for (unsigned i = 0; i < request->forwards; ++i) {
            argv[arg++] = decimal(numbers[n++], input->fds[mount_slot + request->mounts + i]);
            argv[arg++] = decimal(numbers[n++], (int)request->targets[i]);
        }
    }
    argv[arg++] = decimal(numbers[n++], input->fds[3]);
    argv[arg++] = decimal(numbers[n++], request->blocked ? input->fds[5] : -1);
    argv[arg++] = decimal(numbers[n++], input->fds[4]);
    for (unsigned i = 0; i < request->argc; ++i)
        argv[arg++] = request->args[i];
    argv[arg] = NULL;
    char *const env[] = { NULL };
    execve(argv[0], argv, env);
    fail("execute guest startup helper");
}

static void answer(int channel, unsigned code)
{
    unsigned char value = (unsigned char)code;
    (void)send(channel, &value, 1, MSG_NOSIGNAL);
}

static void supervise(int channel, uid_t uid, gid_t gid)
{
    struct input input = {0};
    struct launch request = {0};
    if (stopping || receive(channel, &input) < 0 || stopping)
        _exit(125);
    if (input.length == 4 && input.fd_count == 0 && memcmp(input.data, "PING", 4) == 0) {
        answer(channel, 0);
        _exit(0);
    }
    if (parse(&input, &request) < 0) {
        answer(channel, 125);
        _exit(125);
    }
    pid_t supervisor = getpid();
    pid_t child = fork();
    if (child == 0) {
        close(channel);
        enter(&input, &request, uid, gid, supervisor);
    }
    close_fds(&input);
    if (child < 0) {
        answer(channel, 125);
        _exit(125);
    }
    siginfo_t ended = {0};
    struct pollfd client = { .fd = channel, .events = POLLIN | POLLRDHUP };
    while (!stopping && waitid(P_PID, child, &ended, WEXITED | WNOHANG | WNOWAIT) == 0 && !ended.si_pid) {
        int result = poll(&client, 1, 100);
        if (result != 0 && !(result < 0 && errno == EINTR))
            break;
    }
    // Keep the leader unreaped until the process group has been signaled.
    kill(-child, SIGKILL);
    if (!ended.si_pid)
        kill(child, SIGKILL);
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            answer(channel, 125);
            _exit(125);
        }
    }
    answer(channel, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    _exit(0);
}

static unsigned free_worker(pid_t workers[MAX_WORKERS])
{
    unsigned slot = MAX_WORKERS;
    for (unsigned i = 0; i < MAX_WORKERS; ++i) {
        if (workers[i] && waitpid(workers[i], NULL, WNOHANG) > 0)
            workers[i] = 0;
        if (!workers[i] && slot == MAX_WORKERS)
            slot = i;
    }
    return slot;
}

static void stop_workers(pid_t workers[MAX_WORKERS])
{
    for (unsigned i = 0; i < MAX_WORKERS; ++i)
        if (workers[i])
            kill(workers[i], SIGTERM);
    for (unsigned i = 0; i < MAX_WORKERS; ++i)
        if (workers[i])
            while (waitpid(workers[i], NULL, 0) < 0 && errno == EINTR)
                continue;
}

int main(int argc, char **argv)
{
    const char *program = argv[0];
    int check = argc == 5 && strcmp(argv[1], "--check") == 0;
    if (check) {
        --argc;
        ++argv;
    }
    if (argc != 4 || geteuid() != 0 || !absolute_path(argv[1])) {
        fprintf(stderr, "Usage as root: %s [--check] /root-owned/session/chroot.sock APP_UID APP_GID\n", program);
        return 2;
    }
    uid_t uid = parse_id(argv[2]);
    gid_t gid = parse_id(argv[3]);
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd)
            fail("open host service streams");
    }
    if (syscall(SYS_close_range, 3u, ~0u, 0u) < 0)
        fail("close inherited host descriptors");
    char *directory = strdup(argv[1]);
    if (!directory)
        fail("allocate host socket path");
    char *name = strrchr(directory, '/');
    *name++ = '\0';
    struct sockaddr_un endpoint = { .sun_family = AF_UNIX };
    if (!*directory || strlen(argv[1]) >= sizeof(endpoint.sun_path) || strcmp(name, WORK_MOUNT) == 0)
        return 2;
    strcpy(endpoint.sun_path, name);
    int parent = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat attrs;
    if (parent < 0 || fstat(parent, &attrs) < 0 || attrs.st_uid != 0 || attrs.st_mode & 022 || fchdir(parent) < 0) {
        fputs("Chroot host socket directory must be root-owned and protected from writes by other users\n", stderr);
        return 2;
    }
    close(parent);
    umask(077);
    if (mkdir(WORK_MOUNT, 0700) < 0)
        fail("create temporary mount workspace");
    int result = 125, owned_socket = 0;
    int listener = -1;
    pid_t test = fork();
    if (test == 0)
        probe(uid, gid);
    int status;
    if (test < 0 || waitpid(test, &status, 0) != test || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        goto done;
    if (check) {
        puts("PASS: private mounts, read-only binding, chroot and ordinary UID/GID");
        result = 0;
        goto done;
    }
    listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&endpoint, sizeof(endpoint)) < 0) {
        perror("bind chroot host socket");
        goto done;
    }
    owned_socket = 1;
    if (chown(name, uid, gid) < 0 || chmod(name, 0600) < 0 || listen(listener, 16) < 0) {
        perror("start chroot host listener");
        goto done;
    }
    struct sigaction action = { .sa_handler = stop };
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGCHLD, SIG_DFL);
    pid_t host = getpid();
    pid_t workers[MAX_WORKERS] = {0};
    result = 0;
    while (!stopping) {
        unsigned slot = free_worker(workers);
        struct pollfd pending = { .fd = listener, .events = POLLIN };
        if (poll(&pending, 1, 250) <= 0)
            continue;
        int channel = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (channel < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED)
                continue;
            perror("accept chroot launch");
            result = 125;
            break;
        }
        struct ucred peer;
        socklen_t length = sizeof(peer);
        if (getsockopt(channel, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0 && peer.uid == uid && peer.gid == gid) {
            pid_t worker = slot == MAX_WORKERS ? -1 : fork();
            if (worker == 0) {
                close(listener);
                watch_parent(host, SIGTERM);
                supervise(channel, uid, gid);
            }
            if (worker < 0)
                answer(channel, 125);
            else
                workers[slot] = worker;
        }
        close(channel);
    }
    stop_workers(workers);
done:
    if (listener >= 0)
        close(listener);
    if (owned_socket)
        unlink(name);
    rmdir(WORK_MOUNT);
    free(directory);
    return result;
}
