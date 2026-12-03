#pragma once

#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

struct stat {
  uint64_t dev, ino, nlink;
  uint32_t mode, uid, gid, padding;
  uint64_t rdev;
  int64_t size, blksize, blocks;
  int64_t times[6], reserved[3];
};

struct statfs {
  int64_t type, bsize, blocks, bfree, bavail, files, ffree;
  int32_t fsid[2];
  int64_t namelen, frsize, flags, spare[4];
};

struct statx_timestamp {
  int64_t seconds;
  uint32_t nanoseconds;
  int32_t reserved;
};

struct statx {
  uint32_t mask, blksize;
  uint64_t attributes;
  uint32_t nlink, uid, gid;
  uint16_t mode, padding;
  uint64_t ino, size, blocks, attributes_mask;
  struct statx_timestamp atime, btime, ctime, mtime;
  uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
  uint64_t reserved[14];
};

struct linux_dirent64 {
  uint64_t ino;
  int64_t next;
  uint16_t length;
  uint8_t type;
  char name[];
};

enum { RENAME_NOREPLACE = 1, STATX_BASIC_STATS = 0x7ff, O_PATH = 010000000, AT_REMOVEDIR = 0x200 };

int stat(const char *path, struct stat *result);
int lstat(const char *path, struct stat *result);
int fstat(int fd, struct stat *result);
int fstatat(int fd, const char *path, struct stat *result, int flags);
int statx(int fd, const char *path, int flags, unsigned mask, struct statx *result);
int statfs(const char *path, struct statfs *result);
int fstatfs(int fd, struct statfs *result);
int access(const char *path, int mode);
int faccessat(int fd, const char *path, int mode, int flags);
int fchdir(int fd);
ssize_t getdents64(int fd, void *buf, size_t size);
ssize_t pread(int fd, void *buf, size_t size, off_t offset);
ssize_t readlink(const char *path, char *buf, size_t size);
ssize_t readlinkat(int fd, const char *path, char *buf, size_t size);
ssize_t getrandom(void *buf, size_t size, unsigned flags);
int fsync(int fd);
int ftruncate(int fd, off_t length);
int truncate(const char *path, off_t length);
int mkdir(const char *path, unsigned mode);
int mkdirat(int fd, const char *path, unsigned mode);
int rename(const char *source, const char *target);
int renameat(int from, const char *source, int to, const char *target);
int renameat2(int from, const char *source, int to, const char *target, unsigned flags);
int unlinkat(int fd, const char *path, int flags);
int unlink(const char *path);
int rmdir(const char *path);
