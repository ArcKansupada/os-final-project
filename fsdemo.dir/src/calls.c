#include "calls.h"

_Static_assert(sizeof(struct stat) == 144, "Linux stat size");
_Static_assert(sizeof(struct statfs) == 120, "Linux statfs size");
_Static_assert(sizeof(struct statx) == 256, "Linux statx size");
_Static_assert(offsetof(struct linux_dirent64, name) == 19, "Linux directory entry layout");

enum {
  STAT = 4, FSTAT = 5, LSTAT = 6, PREAD64 = 17, ACCESS = 21, FSYNC = 74,
  TRUNCATE = 76, FTRUNCATE = 77, FCHDIR = 81, RENAME = 82, MKDIR = 83, RMDIR = 84,
  UNLINK = 87, READLINK = 89, STATFS = 137, FSTATFS = 138, GETDENTS64 = 217,
  MKDIRAT = 258, NEWFSTATAT = 262, UNLINKAT = 263, RENAMEAT = 264, READLINKAT = 267, FACCESSAT = 269,
  RENAMEAT2 = 316, GETRANDOM = 318, STATX = 332, FACCESSAT2 = 439
};

int stat(const char *path, struct stat *result) {
  return syscall(STAT, (long)path, (long)result, 0, 0, 0, 0);
}

int lstat(const char *path, struct stat *result) {
  return syscall(LSTAT, (long)path, (long)result, 0, 0, 0, 0);
}

int fstat(int fd, struct stat *result) {
  return syscall(FSTAT, fd, (long)result, 0, 0, 0, 0);
}

int fstatat(int fd, const char *path, struct stat *result, int flags) {
  return syscall(NEWFSTATAT, fd, (long)path, (long)result, flags, 0, 0);
}

int statx(int fd, const char *path, int flags, unsigned mask, struct statx *result) {
  return syscall(STATX, fd, (long)path, flags, mask, (long)result, 0);
}

int statfs(const char *path, struct statfs *result) {
  return syscall(STATFS, (long)path, (long)result, 0, 0, 0, 0);
}

int fstatfs(int fd, struct statfs *result) {
  return syscall(FSTATFS, fd, (long)result, 0, 0, 0, 0);
}

int access(const char *path, int mode) {
  return syscall(ACCESS, (long)path, mode, 0, 0, 0, 0);
}

int faccessat(int fd, const char *path, int mode, int flags) {
  if (flags == 0) return syscall(FACCESSAT, fd, (long)path, mode, 0, 0, 0);
  return syscall(FACCESSAT2, fd, (long)path, mode, flags, 0, 0);
}

int fchdir(int fd) {
  return syscall(FCHDIR, fd, 0, 0, 0, 0, 0);
}

ssize_t getdents64(int fd, void *buf, size_t size) {
  return syscall(GETDENTS64, fd, (long)buf, size, 0, 0, 0);
}

ssize_t pread(int fd, void *buf, size_t size, off_t offset) {
  return syscall(PREAD64, fd, (long)buf, size, offset, 0, 0);
}

ssize_t readlink(const char *path, char *buf, size_t size) {
  return syscall(READLINK, (long)path, (long)buf, size, 0, 0, 0);
}

ssize_t readlinkat(int fd, const char *path, char *buf, size_t size) {
  return syscall(READLINKAT, fd, (long)path, (long)buf, size, 0, 0);
}

ssize_t getrandom(void *buf, size_t size, unsigned flags) {
  return syscall(GETRANDOM, (long)buf, size, flags, 0, 0, 0);
}

int fsync(int fd) {
  return syscall(FSYNC, fd, 0, 0, 0, 0, 0);
}

int ftruncate(int fd, off_t length) {
  return syscall(FTRUNCATE, fd, length, 0, 0, 0, 0);
}

int truncate(const char *path, off_t length) {
  return syscall(TRUNCATE, (long)path, length, 0, 0, 0, 0);
}

int mkdir(const char *path, unsigned mode) {
  return syscall(MKDIR, (long)path, mode, 0, 0, 0, 0);
}

int mkdirat(int fd, const char *path, unsigned mode) {
  return syscall(MKDIRAT, fd, (long)path, mode, 0, 0, 0);
}

int rename(const char *source, const char *target) {
  return syscall(RENAME, (long)source, (long)target, 0, 0, 0, 0);
}

int renameat(int from, const char *source, int to, const char *target) {
  return syscall(RENAMEAT, from, (long)source, to, (long)target, 0, 0);
}

int renameat2(int from, const char *source, int to, const char *target, unsigned flags) {
  return syscall(RENAMEAT2, from, (long)source, to, (long)target, flags, 0);
}

int unlinkat(int fd, const char *path, int flags) {
  return syscall(UNLINKAT, fd, (long)path, flags, 0, 0, 0);
}

int unlink(const char *path) {
  return syscall(UNLINK, (long)path, 0, 0, 0, 0, 0);
}

int rmdir(const char *path) {
  return syscall(RMDIR, (long)path, 0, 0, 0, 0, 0);
}
