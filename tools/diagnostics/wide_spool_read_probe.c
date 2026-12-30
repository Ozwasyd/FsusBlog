#define _GNU_SOURCE
#include <unistd.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/types.h>
#include <errno.h>

ssize_t pread(int fd, void *buf, size_t n, off_t off) {
    ssize_t (*real)(int, void *, size_t, off_t) = dlsym(RTLD_NEXT, "pread");
    ssize_t got = real(fd, buf, n, off);
    int saved = errno;
    char line[80];
    int k = snprintf(line, sizeof(line), "PREAD %zd\n", got);
    if (k > 0 && k < (int)sizeof(line)) (void)write(2, line, (size_t)k);
    errno = saved;
    return got;
}
