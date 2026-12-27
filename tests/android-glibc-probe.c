extern long write(int fd, const void *data, unsigned long count);
extern void _exit(int status) __attribute__((noreturn));

#ifdef FLATPAK_FIXTURE
extern int access(const char *path, int mode);
extern unsigned int getuid(void);
extern char *getenv(const char *name);
#endif

void _start(void)
{
#ifdef FLATPAK_FIXTURE
    static const char message[] = "flatpak arm64 glibc application ran uid=";
    unsigned int uid = getuid();
    if (uid < 10000 || access("/.flatpak-info", 4) != 0 || !getenv("COMPAT_PROBE"))
        _exit(42);
    char buffer[12];
    char *end = buffer + sizeof(buffer);
    char *cursor = end;
    *--cursor = '\n';
    do {
        *--cursor = '0' + uid % 10;
        uid /= 10;
    } while (uid);
    if (write(1, message, sizeof(message) - 1) != (long)(sizeof(message) - 1))
        _exit(1);
    _exit(write(1, cursor, end - cursor) == end - cursor ? 0 : 1);
#else
    static const char message[] = "glibc arm64 ELF ran\n";
    _exit(write(1, message, sizeof(message) - 1) == (long)(sizeof(message) - 1) ? 0 : 1);
#endif
}
