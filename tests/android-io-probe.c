#include <asm/unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

enum { block_size = 1024 * 1024, blocks = 64, file_count = 1024, file_size = 4096 };
static unsigned char buffer[block_size];

/* One Linux ARM64 executable for all paths, including Android without a glibc loader. */
__asm__(".global _start\n"
        "_start:\n"
        "mov x0, sp\n"
        "b probe_main\n");

static long call(long number, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory", "cc");
    return x0;
}

static size_t length(const char *text) {
    size_t n = 0;
    while (text[n]) {
        ++n;
    }
    return n;
}

static int equal(const char *left, const char *right) {
    while (*left && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

static void output(int fd, const char *text) {
    call(__NR_write, fd, (long)text, length(text), 0);
}

static void number(uint64_t value) {
    char text[21];
    char *digit = text + sizeof text - 1;
    *digit = '\0';
    do {
        *--digit = '0' + value % 10;
        value /= 10;
    } while (value);
    output(1, digit);
}

static _Noreturn void finish(int code) {
    call(__NR_exit_group, code, 0, 0, 0);
    __builtin_unreachable();
}

static long require(long result, const char *operation) {
    if (result < 0) {
        output(2, operation);
        output(2, " failed\n");
        finish(1);
    }
    return result;
}

static uint64_t now_ns(void) {
    struct timespec clock;
    require(call(__NR_clock_gettime, CLOCK_MONOTONIC, (long)&clock, 0, 0), "clock_gettime");
    return (uint64_t)clock.tv_sec * 1000000000 + clock.tv_nsec;
}

static void transfer(int fd, size_t size, int writing) {
    unsigned char *cursor = buffer;
    while (size) {
        long count = call(writing ? __NR_write : __NR_read, fd, (long)cursor, size, 0);
        if (count == -EINTR) {
            continue;
        }
        require(count ? count : -EIO, writing ? "write" : "read");
        cursor += count;
        size -= (size_t)count;
    }
}

static int open_file(const char *name, int writing) {
    int flags = writing ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY;
    return (int)require(call(__NR_openat, AT_FDCWD, (long)name, flags, 0600), name);
}

static void close_file(int fd) {
    require(call(__NR_close, fd, 0, 0, 0), "close");
}

static uint64_t sequential(int writing) {
    uint64_t start = now_ns();
    int fd = open_file("sequential", writing);
    for (int i = 0; i < blocks; ++i) {
        transfer(fd, sizeof buffer, writing);
    }
    if (writing) {
        require(call(__NR_fdatasync, fd, 0, 0, 0), "fdatasync");
    }
    close_file(fd);
    return now_ns() - start;
}

static uint64_t small_files(int writing) {
    uint64_t start = now_ns();
    for (int i = 0; i < file_count; ++i) {
        char name[] = "file-0000";
        int remaining = i;
        for (int j = 8; j >= 5; --j) {
            name[j] = '0' + remaining % 10;
            remaining /= 10;
        }
        int fd = open_file(name, writing);
        transfer(fd, file_size, writing);
        close_file(fd);
    }
    return now_ns() - start;
}

__attribute__((used)) _Noreturn void probe_main(const uintptr_t *stack) {
    unsigned long argc = stack[0];
    const char *mode = argc > 1 ? (const char *)stack[2] : "";
    if (argc == 2 && equal(mode, "--clock")) {
        number(now_ns());
        output(1, "\n");
        finish(0);
    }
    if (argc != 3 || (!equal(mode, "termux") && !equal(mode, "proot") && !equal(mode, "flatpak"))) {
        output(2, "Usage: android-io-probe {termux|proot|flatpak} DIRECTORY\n");
        finish(2);
    }
    if (equal(mode, "flatpak")) {
        close_file(open_file("/.flatpak-info", 0));
    }
    uint32_t seed = 123456789;
    for (size_t i = 0; i < sizeof buffer; ++i) {
        seed = 1664525 * seed + 1013904223;
        buffer[i] = seed >> 24;
    }
    require(call(__NR_chdir, (long)stack[3], 0, 0, 0), "chdir");
    uint64_t write_ns = sequential(1);
    uint64_t read_ns = sequential(0);
    uint64_t small_create_ns = small_files(1);
    uint64_t small_read_ns = small_files(0);
    output(1, "{\"path\":\"");
    output(1, mode);
    output(1, "\",\"uid\":");
    number((uint64_t)require(call(__NR_getuid, 0, 0, 0, 0), "getuid"));
    output(1, ",\"sequential_bytes\":");
    number(blocks * block_size);
    output(1, ",\"small_count\":");
    number(file_count);
    output(1, ",\"small_bytes\":");
    number(file_size);
    output(1, ",\"write_ns\":");
    number(write_ns);
    output(1, ",\"read_ns\":");
    number(read_ns);
    output(1, ",\"small_create_ns\":");
    number(small_create_ns);
    output(1, ",\"small_read_ns\":");
    number(small_read_ns);
    output(1, "}\n");
    finish(0);
}
