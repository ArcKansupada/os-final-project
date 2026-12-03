#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "calls.h"

enum { ARROW_COLUMN = 46 };
static const char saved_world[] = "world-v2";
static const char fd_text[] = "abcdefgh";
static int recording;

static char row[256];
static size_t used;

static int wait_for_space(void) {
  char key;
  while (read(0, &key, 1) == 1) {
    if (key == ' ') return 1;
  }
  return 0;
}

static void require(int ok, const char *description) {
  if (!ok) {
    write(1, "FAIL: ", 6);
    puts(description);
    _exit(1);
  }
}

static void add(const char *text) {
  while (*text && used < sizeof(row) - 1) row[used++] = *text++;
}

static void add_bytes(const char *bytes, size_t size) {
  for (size_t i = 0; i < size && used < sizeof(row) - 1; i++) row[used++] = bytes[i];
}

static void add_number(uint64_t value) {
  char digits[20];
  int count = 0;
  do {
    digits[count++] = '0' + value % 10;
    value /= 10;
  } while (value != 0);
  while (count > 0 && used < sizeof(row) - 1) row[used++] = digits[--count];
}

static void add_hex(const unsigned char *bytes, size_t size) {
  const char *digits = "0123456789abcdef";
  for (size_t i = 0; i < size && used + 3 < sizeof(row); i++) {
    if (i) row[used++] = ' ';
    row[used++] = digits[bytes[i] >> 4];
    row[used++] = digits[bytes[i] & 15];
  }
}

static void begin(void) {
  used = 0;
  add("  ");
}

static void arrow(void) {
  while (used < ARROW_COLUMN) row[used++] = ' ';
  add(" -> ");
}

static void step(const char *action) {
  begin();
  add(action);
  arrow();
}

static void done(void) {
  row[used] = 0;
  puts(row);
  if (recording) usleep(900000);
}

static void section(const char *title) {
  puts("");
  puts(title);
  if (recording) usleep(1200000);
}

static int read_exact(int fd, void *buffer, size_t size) {
  char *out = buffer;
  while (size > 0) {
    ssize_t count = read(fd, out, size);
    if (count <= 0) return 0;
    out += count;
    size -= count;
  }
  return 1;
}

static int create_file(int dir, const char *name, const void *data, size_t size) {
  int fd = openat(dir, name, O_CREAT | O_EXCL | O_RDWR, 0644);
  require(fd >= 0 && write(fd, data, size) == (ssize_t)size, name);
  return fd;
}

static void expect_bytes(int fd, const char *expected, size_t size) {
  char bytes[32];
  require(size <= sizeof(bytes) && pread(fd, bytes, size, 0) == (ssize_t)size &&
      memcmp(bytes, expected, size) == 0, "read expected file contents");
}

static uint64_t inode_of(int fd) {
  struct stat info;
  require(fstat(fd, &info) == 0, "fstat");
  return info.ino;
}

static void check_save(int world) {
  int fd = openat(world, "save", O_RDONLY);
  struct stat info;
  require(fd >= 0 && fstat(fd, &info) == 0 && info.size == sizeof(saved_world) - 1,
      "replacement save size");
  expect_bytes(fd, saved_world, sizeof(saved_world) - 1);
  require(close(fd) == 0, "close replacement save");
}

static void check_directory_listing(int world) {
  int save = openat(world, "save", O_RDONLY);
  int dir = openat(world, ".", O_RDONLY | O_DIRECTORY);
  struct stat info;
  require(save >= 0 && dir >= 0 && fstat(save, &info) == 0, "get replacement inode for listing");
  _Alignas(struct linux_dirent64) char data[32];
  unsigned seen = 0;
  ssize_t count;
  while ((count = getdents64(dir, data, sizeof(data))) > 0) {
    const struct linux_dirent64 *entry = (const void *)data;
    require(count == 24 && entry->length == count, "read one complete directory record");
    if (entry->ino == info.ino && memcmp(entry->name, "save", sizeof("save")) == 0) seen++;
  }
  require(count == 0 && seen == 1 && close(dir) == 0 && close(save) == 0,
      "directory listing resumes and shows the replacement exactly once");
}

static void add_listing(int parent) {
  int fd = openat(parent, ".", O_RDONLY | O_DIRECTORY);
  require(fd >= 0, "open directory for listing");
  _Alignas(struct linux_dirent64) char data[128];
  int seen = 0;
  ssize_t count;
  const size_t header = offsetof(struct linux_dirent64, name);
  while ((count = getdents64(fd, data, sizeof(data))) > 0) {
    for (size_t pos = 0; pos < (size_t)count;) {
      size_t left = count - pos;
      const struct linux_dirent64 *entry = (const void *)(data + pos);
      require(left > header && entry->length > header && entry->length <= left && entry->length % 8 == 0,
          "get a valid directory record for the listing");
      size_t length = 0;
      while (length < entry->length - header && entry->name[length]) length++;
      require(length > 0 && length < entry->length - header, "find the directory name terminator");
      if (seen) add(", ");
      add_bytes(entry->name, length);
      seen++;
      pos += entry->length;
    }
  }
  require(count == 0 && close(fd) == 0, "finish the directory listing");
}

static void show_random(const char *action, const unsigned char *bytes) {
  step(action);
  if (recording) {
    add_hex(bytes, 8);
    add(" ...");
  } else {
    add("32 bytes");
  }
  done();
}

static void descriptors(int world) {
  section("== File descriptors, paths, /dev/null, /dev/zero ==");
  int fd = create_file(world, "fds", fd_text, sizeof(fd_text) - 1);
  require(close(fd) == 0, "close fd test file");
  fd = openat(world, "fds", O_RDONLY | O_CLOEXEC);
  require(fd >= 0, "open fd test file");
  int copy = dup(fd);
  require(copy >= 0 && dup2(copy, 20) == 20 && dup3(copy, 21, O_CLOEXEC) == 21 &&
      fcntl(copy, F_GETFD, 0L) == 0 && fcntl(21, F_GETFD, 0L) == FD_CLOEXEC,
      "duplicates keep separate close-on-exec flags");
  char byte;
  int bytes_left;
  require(lseek(fd, 2, SEEK_SET) == 2 && read(20, &byte, 1) == 1 && byte == 'c',
      "duplicates share one position");
  begin();
  add("file = \"");
  add(fd_text);
  add("\", seek fd ");
  add_number(fd);
  add(" to 2, read fd 20");
  arrow();
  add("'c' (shared offset)");
  done();
  require(ioctl(21, FIONREAD, (long)&bytes_left) == 0 && bytes_left == 5, "duplicates report unread data");
  step("ioctl(FIONREAD) on fd 21, a dup3 copy");
  add_number(bytes_left);
  add(" bytes left to read");
  done();

  int executable = open("/sbin/init", O_RDONLY);
  require(executable >= 0, "open executable for descriptor inheritance check");
  pid_t child = fork();
  require(child >= 0, "fork for descriptor inheritance check");
  if (child == 0) {
    char *args[] = {"fsdemo", "exec-check", NULL};
    char *env[] = {NULL};
    execveat(executable, "", args, env, AT_EMPTY_PATH);
    require(0, "execute the already-open program");
  }
  int status;
  require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
      "new program verified descriptor inheritance");
  require(close(executable) == 0 && close(21) == 0 && close(20) == 0 && close(copy) == 0 && close(fd) == 0,
      "close verified file descriptors");
  step("fork + exec: fd 20 plain, fd 21 CLOEXEC");
  add("20 still open, 21 closed");
  done();

  int walked = open("/tmp/fsdemo/./stage/../world", O_RDONLY | O_DIRECTORY);
  require(walked >= 0 && inode_of(walked) == inode_of(world) && close(walked) == 0,
      "walk . and .. to the world directory");
  step("open /tmp/fsdemo/./stage/../world");
  add("world dir (inode ");
  add_number(inode_of(world));
  add(")");
  done();

  int null = open("/dev/null", O_RDWR);
  int zero = open("/dev/zero", O_RDONLY);
  unsigned char zeros[4] = {1, 1, 1, 1};
  require(null >= 0 && zero >= 0 && write(null, "x", 1) == 1 && read(null, zeros, 1) == 0 &&
      read(zero, zeros, 4) == 4 && memcmp(zeros, "\0\0\0\0", 4) == 0, "null discards bytes and zero supplies zeros");
  require(close(null) == 0 && close(zero) == 0 && unlinkat(world, "fds", 0) == 0, "close basic devices");
  step("write 1 byte to /dev/null, then read");
  add("1 written, 0 read (EOF)");
  done();
  step("read 4 bytes from /dev/zero");
  add_hex(zeros, 4);
  done();
}

static int old_save, pending;
static char *mapped;
static uint64_t original_inode, replacement_inode;

static void metadata(int stage, int world) {
  section("== File info, truncate, listing, mmap writeback ==");
  const char *path = "/tmp/fsdemo/world/save";
  old_save = create_file(world, "save", "world-v1", 8);
  original_inode = inode_of(old_save);
  step("create world/save = \"world-v1\"");
  add("inode ");
  add_number(original_inode);
  add(", 8 bytes");
  done();

  struct stat by_path, by_dir, link;
  struct statx extended;
  require(stat(path, &by_path) == 0 && fstatat(world, "save", &by_dir, 0) == 0 &&
      by_path.ino == by_dir.ino && by_dir.size == 8, "file metadata agrees through both paths");
  require(statx(world, "save", 0, STATX_BASIC_STATS, &extended) == 0 &&
      (extended.mask & STATX_BASIC_STATS) == STATX_BASIC_STATS &&
      extended.ino == by_path.ino && extended.size == 8, "statx supplies the same file information");
  step("stat, fstatat, statx on world/save");
  add("all: inode ");
  add_number(extended.ino);
  add(", ");
  add_number(extended.size);
  add(" bytes");
  done();

  require(access(path, 0) == 0 && faccessat(world, "save", 4, 0) == 0 &&
      faccessat(world, "save", 1, AT_SYMLINK_NOFOLLOW) == -1 && errno == EACCES,
      "check path and directory-relative access");
  step("access: exists? readable? runnable?");
  add("yes, yes, no (EACCES)");
  done();

  require(lstat("/proc/self/exe", &link) == 0 && (link.mode & 0170000) == 0120000 &&
      stat("/proc/self/exe", &link) == 0 && (link.mode & 0170000) == 0100000, "inspect a link and its target");
  int fd = open("/proc/self/exe", O_PATH | O_NOFOLLOW);
  char bytes[32];
  require(fd >= 0 && readlinkat(fd, "", bytes, 5) == 5 && memcmp(bytes, "/sbin", 5) == 0 &&
      close(fd) == 0, "read the first five bytes of a link through its open descriptor");
  step("lstat vs stat on /proc/self/exe");
  add("symlink vs regular file");
  done();

  require(openat(stage, "pending", O_RDONLY) == -1 && errno == ENOENT, "temporary name starts missing");
  pending = create_file(stage, "pending", "world-v1", 8);
  replacement_inode = inode_of(pending);
  require(replacement_inode != original_inode, "temporary save has its own inode");
  require(ftruncate(pending, 4) == 0 && ftruncate(pending, 8) == 0, "truncate and extend pending save");
  expect_bytes(pending, "worl\0\0\0\0", 8);
  require(lseek(pending, 0, SEEK_CUR) == 8, "positioned read and truncate leave the file offset alone");
  step("ftruncate stage/pending to 4, then to 8");
  add("\"worl\" + 4 zero bytes");
  done();

  mapped = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pending, 0);
  require(mapped != MAP_FAILED, "map pending save");
  memcpy(mapped, saved_world, sizeof(saved_world) - 1);
  int observer = openat(stage, "pending", O_RDONLY);
  require(observer >= 0, "open pending save");
  expect_bytes(observer, saved_world, sizeof(saved_world) - 1);
  require(close(observer) == 0, "close pending observer");
  step("write \"world-v2\" into an mmap of pending");
  add("read() sees \"world-v2\"");
  done();

  require(fsync(pending) == 0, "sync pending save while mapping is live");
  step("fsync(pending) with the mapping still live");
  add("0, pages on disk");
  done();

  step("getdents64 on stage/");
  add_listing(stage);
  done();
}

static uintptr_t read_hex(const char **cursor) {
  uintptr_t value = 0;
  while (**cursor != 0) {
    unsigned digit;
    char ch = **cursor;
    if (ch >= '0' && ch <= '9') digit = ch - '0';
    else if (ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
    else break;
    value = (value << 4) | digit;
    (*cursor)++;
  }
  return value;
}

static int has_shared_mapping(const char *line, uintptr_t address) {
  while (*line) {
    const char *field = line;
    uintptr_t start = read_hex(&field);
    if (*field == '-') {
      field++;
      uintptr_t end = read_hex(&field);
      if (start <= address && address < end && strlen(field) >= 5 && memcmp(field, " rw-s", 5) == 0) {
        return 1;
      }
    }
    while (*line && *line != '\n') line++;
    if (*line) line++;
  }
  return 0;
}

static void namespace_and_special(int stage, int world) {
  section("== Rename, directories, unlink, /proc, random ==");
  require(renameat2(stage, "pending", world, "save", RENAME_NOREPLACE) == -1 && errno == EEXIST,
      "no-replace rename rejects an existing save");
  step("rename pending -> save, RENAME_NOREPLACE");
  add("EEXIST, save is kept");
  done();

  require(renameat(stage, "pending", world, "save") == 0 && fsync(world) == 0 && fsync(stage) == 0,
      "replace save across directories and sync both parents");
  require(openat(stage, "pending", O_RDONLY) == -1 && errno == ENOENT, "renamed source disappears");
  step("rename stage/pending -> world/save");
  add("0");
  done();

  int named = openat(world, "save", O_RDONLY);
  require(named >= 0 && inode_of(named) == replacement_inode, "new open finds the replacement");
  expect_bytes(named, saved_world, sizeof(saved_world) - 1);
  require(close(named) == 0, "close new open of save");
  step("open world/save again");
  add("\"world-v2\" (inode ");
  add_number(replacement_inode);
  add(")");
  done();

  struct stat old_info;
  require(fstat(old_save, &old_info) == 0 && old_info.ino == original_inode && old_info.nlink == 0,
      "old save has no links and its descriptor still works");
  expect_bytes(old_save, "world-v1", 8);
  step("read the fd opened before the rename");
  add("\"world-v1\" (inode ");
  add_number(original_inode);
  add(", 0 links)");
  done();
  check_directory_listing(world);
  require(munmap(mapped, 4096) == 0 && close(pending) == 0 && close(old_save) == 0, "release save descriptors");

  require(mkdirat(stage, "nested", 0755) == 0, "create nested directory");
  step("mkdir stage/nested");
  add("0");
  done();
  require(renameat(stage, "nested", world, "nested") == 0, "move directory across parents");
  int nested = openat(world, "nested", O_RDONLY | O_DIRECTORY);
  int parent = openat(nested, "..", O_RDONLY | O_DIRECTORY);
  require(nested >= 0 && parent >= 0 && inode_of(parent) == inode_of(world), "moved directory points to its new parent");
  step("mv stage/nested -> world/nested");
  add("nested/.. = inode ");
  add_number(inode_of(parent));
  add(" (world)");
  done();
  require(rmdir("/tmp/fsdemo/world") == -1 && errno == ENOTEMPTY, "reject removal of nonempty directory");
  step("rmdir world (still has files)");
  add("ENOTEMPTY");
  done();
  require(close(parent) == 0 && close(nested) == 0 && unlinkat(world, "nested", AT_REMOVEDIR) == 0,
      "remove empty directory");
  step("rmdir world/nested (empty)");
  add("0");
  done();

  int fd = create_file(stage, "unlinked", "still here", 10);
  require(unlinkat(stage, "unlinked", 0) == 0, "remove an open file's name");
  require(openat(stage, "unlinked", O_RDONLY) == -1 && errno == ENOENT, "removed name is gone");
  step("unlink stage/unlinked while it is open");
  add("open() by name: ENOENT");
  done();
  expect_bytes(fd, "still here", 10);
  require(close(fd) == 0, "close unlinked file");
  step("read the still-open fd");
  add("\"still here\"");
  done();

  char executable[64];
  require(readlink("/proc/self/exe", executable, sizeof(executable)) == 10 &&
      memcmp(executable, "/sbin/init", 10) == 0, "read running executable path");
  step("readlink /proc/self/exe");
  add_bytes(executable, 10);
  done();

  fd = openat(world, "save", O_RDWR);
  require(fd >= 0, "open save for process maps");
  void *map = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  require(map != MAP_FAILED, "make mapping for process maps");
  int maps = open("/proc/self/maps", O_RDONLY);
  require(maps >= 0, "open process maps");
  char text[4096];
  ssize_t count = read(maps, text, sizeof(text) - 1);
  require(count > 0, "read process maps");
  text[count] = 0;
  require(has_shared_mapping(text, (uintptr_t)map), "process maps shows the save as writable and shared");
  require(close(maps) == 0 && munmap(map, 4096) == 0 && close(fd) == 0, "release process maps descriptors");
  step("mmap world/save, read /proc/self/maps");
  add("lists it as rw-s");
  done();

  unsigned char random[32];
  require(getrandom(random, sizeof(random), 0) == sizeof(random), "getrandom returns 32 bytes");
  show_random("getrandom(32 bytes)", random);
  require(getrandom(random, sizeof(random), 0x80000000u) == -1 && errno == EINVAL, "reject invalid random flags");
  step("getrandom with an unknown flag");
  add("EINVAL");
  done();
  const char *devices[] = {"/dev/random", "/dev/urandom"};
  const char *actions[] = {"read 32 bytes from /dev/random", "read 32 bytes from /dev/urandom"};
  for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
    int device = open(devices[i], O_RDONLY);
    require(device >= 0 && read_exact(device, random, sizeof(random)) && close(device) == 0, devices[i]);
    show_random(actions[i], random);
  }

  struct statfs by_name, by_fd;
  require(statfs("/tmp/fsdemo/world/save", &by_name) == 0 && fstatfs(world, &by_fd) == 0 &&
      by_name.type == by_fd.type && by_name.blocks == by_fd.blocks, "filesystem reports the same capacity by name and descriptor");
  step("statfs(path) vs fstatfs(fd)");
  add("both: ext2, ");
  add_number(by_fd.blocks);
  add(" blocks");
  done();

  char cwd[32];
  int start = open(".", O_RDONLY | O_DIRECTORY);
  require(start >= 0 && fchdir(world) == 0 && getcwd(cwd, sizeof(cwd)) != NULL &&
      strlen(cwd) == sizeof("/tmp/fsdemo/world") - 1 && memcmp(cwd, "/tmp/fsdemo/world", sizeof("/tmp/fsdemo/world")) == 0,
      "change working directory through an open directory");
  step("fchdir(world fd), then getcwd");
  add(cwd);
  done();
  fd = create_file(world, "scratch", "data", 4);
  require(rename("scratch", "resized") == 0 && truncate("resized", 2) == 0 && unlink("resized") == 0,
      "rename, truncate, and unlink through relative paths");
  expect_bytes(fd, "da", 2);
  require(close(fd) == 0 && fchdir(start) == 0 && close(start) == 0, "restore working directory after relative calls");
  step("relative rename, truncate(2), unlink");
  add("open fd reads \"da\"");
  done();
}

static void check_large_file(int world) {
  enum { PAGE_BYTES = 4096, PAGES = 12 * 1024 * 1024 / PAGE_BYTES };
  char block[PAGE_BYTES], actual[PAGE_BYTES];
  memset(block, 'L', sizeof(block));
  int fd = create_file(world, "large", "", 0);
  for (int page = 0; page < PAGES; page++) {
    block[0] = page & 255;
    block[1] = page >> 8;
    require(write(fd, block, sizeof(block)) == sizeof(block), "allocate and write the 12 MiB fixture");
  }
  struct stat info;
  require(fstat(fd, &info) == 0 && info.size == PAGES * PAGE_BYTES && info.blocks >= info.size / 512 &&
      fsync(fd) == 0, "large fixture is fully allocated and synced");
  for (int page = 0; page < PAGES; page++) {
    block[0] = page & 255;
    block[1] = page >> 8;
    require(pread(fd, actual, sizeof(actual), (off_t)page * PAGE_BYTES) == sizeof(actual) &&
        memcmp(actual, block, sizeof(actual)) == 0, "read back every byte of the large fixture");
  }
  require(close(fd) == 0 && unlinkat(world, "large", 0) == 0, "remove the large fixture");
  step("write, fsync, read back a 12 MiB file");
  add_number(PAGES);
  add(" pages match");
  done();
}

int main(int argc, char **argv) {
  if (argc == 2 && strlen(argv[1]) == sizeof("exec-check") - 1 &&
      memcmp(argv[1], "exec-check", sizeof("exec-check")) == 0) {
    require(fcntl(20, F_GETFD, 0L) == 0, "ordinary descriptor survived exec");
    require(fcntl(21, F_GETFD, 0L) == -1 && errno == EBADF, "flagged descriptor was closed on exec");
    expect_bytes(20, fd_text, sizeof(fd_text) - 1);
    return 0;
  }
  int world = open("/tmp/fsdemo/world", O_RDONLY | O_DIRECTORY);
  if (world >= 0) {
    check_save(world);
    puts("*** after reboot: /tmp/fsdemo/world/save still reads \"world-v2\"");
    require(close(world) == 0, "close persisted world directory");
    return 0;
  }
  require(errno == ENOENT, "check for a saved demo");
  puts("*** filesystem demo on the course kernel");
  puts("Press Space for a slow, recorded run. Automated input runs straight through.");
  recording = wait_for_space();
  if (recording) puts("\033[2J\033[H*** filesystem demo on the course kernel");

  require(mkdir("/tmp/fsdemo", 0755) == 0, "create demo directory under /tmp");
  int root = open("/tmp/fsdemo", O_RDONLY | O_DIRECTORY);
  require(root >= 0 && mkdirat(root, "stage", 0755) == 0 && mkdirat(root, "world", 0755) == 0,
      "create staging and world directories");
  int stage = openat(root, "stage", O_RDONLY | O_DIRECTORY);
  world = openat(root, "world", O_RDONLY | O_DIRECTORY);
  struct statfs capacity;
  require(stage >= 0 && world >= 0 && fstatfs(world, &capacity) == 0 && capacity.type == 0xef53 &&
      capacity.bsize == 4096 && capacity.blocks > capacity.bfree && capacity.bfree > 0, "read ext2 capacity");
  section("== Setup ==");
  step("mkdir /tmp/fsdemo, stage/, world/");
  add("ext2, 4096-byte blocks");
  done();

  descriptors(world);
  metadata(stage, world);
  namespace_and_special(stage, world);
  if (capacity.bfree * capacity.bsize >= 16 * 1024 * 1024) check_large_file(world);
  require(close(stage) == 0 && rmdir("/tmp/fsdemo/stage") == 0 && fsync(root) == 0, "sync final demo tree");
  require(close(world) == 0 && close(root) == 0, "close demo directories");
  puts("");
  puts("*** filesystem demo passed");
  if (recording) {
    puts("Press Space to exit.");
    wait_for_space();
  }
  return 0;
}