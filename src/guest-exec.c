#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define MAX_FORWARD_FDS 64

struct fd_mapping {
    int source;
    int target;
};

static int parse_number(const char *text)
{
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    return errno || end == text || *end || value < 0 || value > INT_MAX ? -1 : (int)value;
}

static int is_target(const struct fd_mapping *map, int count, int fd)
{
    for (int i = 0; i < count; i++) {
        if (map[i].target == fd)
            return 1;
    }
    return 0;
}

static int restore_fds(struct fd_mapping *map, int count)
{
    /* Save sources that another mapping would overwrite, including FD swaps. */
    for (int i = 0; i < count; i++) {
        int source = map[i].source;
        if (source == map[i].target || !is_target(map, count, source))
            continue;
        int minimum = 3;
        for (;;) {
            int duplicate = fcntl(source, F_DUPFD_CLOEXEC, minimum);
            if (duplicate < 0)
                return -1;
            if (!is_target(map, count, duplicate)) {
                map[i].source = duplicate;
                break;
            }
            close(duplicate);
            minimum = duplicate + 1;
        }
        close(source);
    }
    for (int i = 0; i < count; i++) {
        if (map[i].source == map[i].target)
            continue;
        if (dup2(map[i].source, map[i].target) < 0)
            return -1;
        close(map[i].source);
    }
    return 0;
}

static char **read_environment(int fd)
{
    char *data = malloc(128 * 1024 + 1);
    char **values = NULL;
    if (!data)
        return NULL;

    size_t length = 0;
    for (;;) {
        ssize_t count = read(fd, data + length, 128 * 1024 + 1 - length);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            break;
        length += (size_t)count;
        if (length > 128 * 1024)
            break;
        if (count == 0) {
            if (length && data[length - 1] != '\0')
                break;
            size_t entries = 0;
            for (size_t i = 0; i < length; i++)
                entries += data[i] == '\0';
            values = calloc(entries + 1, sizeof(*values));
            if (values) {
                char *cursor = data;
                for (size_t i = 0; i < entries; i++) {
                    values[i] = cursor;
                    cursor += strlen(cursor) + 1;
                }
                if (entries)
                    return values;
            }
            break;
        }
    }
    free(data);
    return values;
}

static int probe_ptrace(void)
{
    pid_t child = fork();
    if (child == -1) {
        perror("fork");
        return 1;
    }
    if (child == 0) {
        if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) == -1) {
            perror("PTRACE_TRACEME");
            _exit(1);
        }
        _exit(0);
    }
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    return waited == child && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--probe-ptrace") == 0)
        return probe_ptrace();
    struct fd_mapping map[MAX_FORWARD_FDS];
    int count = 0;
    int setup = 1;
    if (argc > 2 && strcmp(argv[1], "--forward-fds") == 0) {
        count = parse_number(argv[2]);
        if (count < 1 || count > MAX_FORWARD_FDS || argc < 7 + 2 * count)
            return 125;
        setup = 3 + 2 * count;
        for (int i = 0; i < count; i++) {
            map[i].source = parse_number(argv[3 + 2 * i]);
            map[i].target = parse_number(argv[4 + 2 * i]);
            if (map[i].source < 3 || map[i].target < 3)
                return 125;
        }
    }
    if (argc < setup + 4)
        return 125;
    int pid_fd = atoi(argv[setup]);
    int block_fd = atoi(argv[setup + 1]);
    int env_fd = atoi(argv[setup + 2]);
    char **environment = read_environment(env_fd);
    close(env_fd);
    if (!environment) {
        fprintf(stderr, "flatpak-compat: unable to read the guest environment\n");
        return 125;
    }
    if (dprintf(pid_fd, "%ld\n", (long)getpid()) < 0)
        return 125;
    close(pid_fd);
    if (block_fd >= 0) {
        char byte;
        ssize_t count;
        do {
            count = read(block_fd, &byte, 1);
        } while (count < 0 && errno == EINTR);
        close(block_fd);
    }

    if (restore_fds(map, count) < 0) {
        perror("flatpak-compat: restore guest descriptors");
        return 125;
    }
    const char *program = argv[setup + 3];
    if (environment[0] && !strncmp(environment[0], "=argv0=", 7)) {
        argv[setup + 3] = environment[0] + 7;
        ++environment;
    }
    environ = environment;
    execvp(program, argv + setup + 3);
    int status = errno == ENOENT ? 127 : 126;
    perror("flatpak-compat: exec guest command");
    return status;
}
