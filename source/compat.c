#define _LARGEFILE64_SOURCE
#include <sys/stat.h>

extern int __fxstat(int, int, struct stat *);
extern int __xstat64(int, const char *, struct stat64 *);
extern int __fxstatat(int, int, const char *, struct stat *, int);

int fstat(int fd, struct stat *s) { return __fxstat(0, fd, s); }
int stat64(const char *file, struct stat64 *s) { return __xstat64(0, file, s); }
int fstatat(int fd, const char *file, struct stat *s, int flags) { return __fxstatat(0, fd, file, s, flags); }
