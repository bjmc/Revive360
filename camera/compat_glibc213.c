/*
 * Bookworm's armel headers, with _FILE_OFFSET_BITS=64, redirect stat/fstat/
 * lstat/fcntl to stat64/fstat64/lstat64/fcntl64, which the camera's glibc 2.13
 * exports only as __xstat64/__fxstat64/__lxstat64/__fcntl (GLIBC_2.4).
 */
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>

int __xstat64(int, const char *, struct stat64 *);
int __fxstat64(int, int, struct stat64 *);
int __lxstat64(int, const char *, struct stat64 *);
int __fcntl(int, int, ...);

int stat64(const char *p, struct stat64 *b) { return __xstat64(3, p, b); }
int fstat64(int fd, struct stat64 *b) { return __fxstat64(3, fd, b); }
int lstat64(const char *p, struct stat64 *b) { return __lxstat64(3, p, b); }

int fcntl64(int fd, int cmd, ...)
{
    va_list ap;
    void *arg;
    va_start(ap, cmd);
    arg = va_arg(ap, void *);
    va_end(ap);
    return __fcntl(fd, cmd, arg);
}
