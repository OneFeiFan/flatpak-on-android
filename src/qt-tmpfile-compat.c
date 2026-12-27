#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>

static int open_named(const char *path, int flags, va_list args,
                      int (*open_at)(int, const char *, int, ...))
{
    /* Qt commits unnamed files through /proc/self/fd. Android can allow the
       open and deny the later link. Report unsupported early so Qt uses its
       named temporary file and atomic rename path. */
    if ((flags & O_TMPFILE) == O_TMPFILE) {
        errno = EOPNOTSUPP;
        return -1;
    }
    mode_t mode = flags & O_CREAT ? va_arg(args, mode_t) : 0;
    return open_at(AT_FDCWD, path, flags, mode);
}

int open(const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int result = open_named(path, flags, args, openat);
    va_end(args);
    return result;
}

int open64(const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int result = open_named(path, flags, args, openat64);
    va_end(args);
    return result;
}
