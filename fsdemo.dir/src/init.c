#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "calls.h"

enum { WORKERS = 4, ROUNDS = 32, RECORD_BYTES = 8192 };
static const char saved_world[] = "world-v2";
static int recording;

static int wait_for_space(void) {
  char key;
  while (read(0, &key, 1) == 1) {
    if (key == ' ') return 1;
  }
  return 0;
}

static void pause_for_recording(void) {
  if (!recording) return;
  puts("Press Space to continue.");
  wait_for_space();
}

static void test_detail(const char *line) {
  if (!recording) puts(line);
}

static void print_bytes(const char *label, const char *bytes, size_t size) {
  write(1, label, strlen(label));
  write(1, bytes, size);
  puts("");
}

static void require(int ok, const char *description) {
  if (!ok) {
    write(1, "FAIL: ", 6);
    puts(description);
    _exit(1);
  }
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

static void expect_bytes(int fd, const char *expected, size_t size, const char *label) {
  char bytes[32];
  require(size <= sizeof(bytes) && pread(fd, bytes, size, 0) == (ssize_t)size &&
      memcmp(bytes, expected, size) == 0, "read expected file contents");
  if (label && !recording) print_bytes(label, bytes, size);
}

static void check_save(int world) {
  int fd = openat(world, "save", O_RDONLY);
  struct stat info;
  require(fd >= 0 && fstat(fd, &info) == 0 && info.size == sizeof(saved_world) - 1,
      "replacement save size");
  expect_bytes(fd, saved_world, sizeof(saved_world) - 1, NULL);
  require(close(fd) == 0, "close replacement save");
}

static void show_save_row(int fd, const char *label, const char *expected, uint64_t inode, const char *identity) {
  struct stat info;
  char data[sizeof(saved_world) - 1];
  require(fd >= 0 && fstat(fd, &info) == 0 && info.ino == inode && info.size == sizeof(data),
      "observed save has the expected inode and length");
  require(pread(fd, data, sizeof(data), 0) == sizeof(data) && memcmp(data, expected, sizeof(data)) == 0,
      "observed save has the expected contents");
  write(1, label, strlen(label));
  write(1, data, sizeof(data));
  puts(identity);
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

static void show_directory(int parent, const char *label) {
  int fd = openat(parent, ".", O_RDONLY | O_DIRECTORY);
  require(fd >= 0, "open directory for live listing");
  if (!recording) write(1, label, strlen(label));
  _Alignas(struct linux_dirent64) char data[128];
  int seen = 0;
  ssize_t count;
  const size_t header = offsetof(struct linux_dirent64, name);
  while ((count = getdents64(fd, data, sizeof(data))) > 0) {
    for (size_t pos = 0; pos < (size_t)count;) {
      size_t left = count - pos;
      const struct linux_dirent64 *entry = (const void *)(data + pos);
      require(left > header && entry->length > header && entry->length <= left && entry->length % 8 == 0,
          "get a valid directory record for the live listing");
      size_t length = 0;
      while (length < entry->length - header && entry->name[length]) length++;
      require(length > 0 && length < entry->length - header, "find the directory name terminator");
      int dot = entry->name[0] == '.' && (length == 1 || (length == 2 && entry->name[1] == '.'));
      if (!dot) {
        if (!recording) {
          write(1, " ", 1);
          write(1, entry->name, length);
        }
        seen++;
      }
      pos += entry->length;
    }
  }
  require(count == 0 && close(fd) == 0, "finish the live directory listing");
  if (!recording) {
    if (seen == 0) write(1, " (empty)", 8);
    puts("");
  }
}

static void show_tmp_tree(int stage, int world) {
  show_directory(stage, "  /tmp/fsdemo/stage/:");
  show_directory(world, "  /tmp/fsdemo/world/:");
}

static void demo_save(int stage, int world) {
  test_detail("[1/5] Replace a world save under /tmp/fsdemo");
  puts("  Path or open file            Contents   Inode");
  int old = create_file(world, "save", "world-v1", 8);
  struct stat original, replacement;
  require(fstat(old, &original) == 0, "get original inode");
  int named = openat(world, "save", O_RDONLY);
  if (recording) puts("\n1. Before writing");
  else puts("Before writing the temporary save");
  show_save_row(named, "  world/save                   ", "world-v1", original.ino, "   A");
  require(close(named) == 0, "close observer's first open");
  require(openat(stage, "pending", O_RDONLY) == -1 && errno == ENOENT, "temporary name starts missing");
  puts("  stage/pending                missing");
  show_tmp_tree(stage, world);
  pause_for_recording();
  int fresh = create_file(stage, "pending", "world-v1", 8);
  require(fstat(fresh, &replacement) == 0 && replacement.ino != original.ino, "temporary save has its own inode");
  require(ftruncate(fresh, 4) == 0 && ftruncate(fresh, 8) == 0, "truncate and extend pending save");
  expect_bytes(fresh, "worl\0\0\0\0", 8, NULL);
  require(lseek(fresh, 0, SEEK_CUR) == 8, "positioned read and truncate leave the file offset alone");

  char *mapped = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fresh, 0);
  require(mapped != MAP_FAILED, "map pending save");
  memcpy(mapped, saved_world, sizeof(saved_world) - 1);
  if (recording) puts("\n2. Temporary save written");
  else puts("After writing through the memory mapping, before sync");
  named = openat(world, "save", O_RDONLY);
  show_save_row(named, "  world/save                   ", "world-v1", original.ino, "   A");
  require(close(named) == 0, "close observer's live save before rename");
  named = openat(stage, "pending", O_RDONLY);
  show_save_row(named, "  stage/pending                ", saved_world, replacement.ino, "   B");
  require(close(named) == 0, "close observer's temporary save");
  show_tmp_tree(stage, world);
  pause_for_recording();

  require(fsync(fresh) == 0, "sync pending save while mapping is live");
  require(renameat2(stage, "pending", world, "save", RENAME_NOREPLACE) == -1 && errno == EEXIST,
      "no-replace rename rejects an existing save");
  require(renameat(stage, "pending", world, "save") == 0 && fsync(world) == 0 && fsync(stage) == 0,
      "replace save across directories and sync both parents");
  if (recording) puts("\n3. After sync and rename");
  else puts("After sync and rename");
  named = openat(world, "save", O_RDONLY);
  show_save_row(named, "  world/save                   ", saved_world, replacement.ino, "   B");
  require(close(named) == 0, "close observer's live save after rename");
  require(openat(stage, "pending", O_RDONLY) == -1 && errno == ENOENT, "renamed source disappears");
  puts("  stage/pending                missing");
  show_save_row(old, "  File opened at the start     ", "world-v1", original.ino, "   A");
  puts("  A = original file, B = replacement file");
  show_tmp_tree(stage, world);
  check_directory_listing(world);
  struct stat info;
  require(fstat(old, &info) == 0 && info.nlink == 0, "old save has no links and its descriptor still works");
  require(munmap(mapped, 4096) == 0 && close(fresh) == 0 && close(old) == 0, "release save descriptors");
  test_detail("ok: renamed world-v2 over world-v1; the original descriptor still reads world-v1");
}

static void demo_directories(int stage, int world) {
  test_detail("[2/5] Move a directory, check its new parent, and remove a file that is still open.");
  require(mkdirat(stage, "nested", 0755) == 0, "create nested directory");
  require(renameat(stage, "nested", world, "nested") == 0, "move directory across parents");
  int nested = openat(world, "nested", O_RDONLY | O_DIRECTORY);
  int parent = openat(nested, "..", O_RDONLY | O_DIRECTORY);
  struct stat expected, actual;
  require(nested >= 0 && parent >= 0 && fstat(world, &expected) == 0 && fstat(parent, &actual) == 0 &&
      actual.ino == expected.ino, "moved directory points to its new parent");
  require(rmdir("/tmp/fsdemo/world") == -1 && errno == ENOTEMPTY, "reject removal of nonempty directory");
  require(close(parent) == 0 && close(nested) == 0 && unlinkat(world, "nested", AT_REMOVEDIR) == 0,
      "remove empty directory");
  int fd = create_file(stage, "unlinked", "still here", 10);
  require(unlinkat(stage, "unlinked", 0) == 0, "remove an open file's name");
  require(openat(stage, "unlinked", O_RDONLY) == -1 && errno == ENOENT, "removed name is gone");
  expect_bytes(fd, "still here", 10, "  The unlinked file still reads: ");
  require(close(fd) == 0, "close unlinked file");
  test_detail("ok: directory move updates ..; rmdir and unlink preserve the expected lifetime rules");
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

static void demo_pseudo_files(int world) {
  test_detail("[3/5] Read the running executable path, inspect a memory mapping, and request random bytes.");
  char executable[64];
  require(readlink("/proc/self/exe", executable, sizeof(executable)) == 10 &&
      memcmp(executable, "/sbin/init", 10) == 0, "read running executable path");
  if (!recording) print_bytes("  Running executable: ", executable, 10);
  int fd = openat(world, "save", O_RDWR);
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
  test_detail("ok: /proc/self/exe is /sbin/init; /proc/self/maps lists the writable shared save mapping");

  char random[32];
  require(getrandom(random, sizeof(random), 0) == sizeof(random), "getrandom returns 32 bytes");
  require(getrandom(random, sizeof(random), 0x80000000u) == -1 && errno == EINVAL, "reject invalid random flags");
  const char *devices[] = {"/dev/random", "/dev/urandom"};
  for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
    int device = open(devices[i], O_RDONLY);
    require(device >= 0 && read_exact(device, random, sizeof(random)) && close(device) == 0, devices[i]);
  }
  test_detail("ok: getrandom, /dev/random, and /dev/urandom each return 32 bytes");
}

static void claim_name(char name[8], unsigned round) {
  memcpy(name, "claim00", 8);
  name[5] += round / 10;
  name[6] += round % 10;
}

static void check_interfaces(int world) {
  test_detail("[4/5] Check Linux file information, descriptor controls, and basic devices.");
  const char *path = "/tmp/fsdemo/world/save";
  struct stat by_path, by_dir, link;
  struct statx extended;
  struct statfs by_name, by_fd;
  require(stat(path, &by_path) == 0 && fstatat(world, "save", &by_dir, 0) == 0 &&
      by_path.ino == by_dir.ino && by_dir.size == 8, "file metadata agrees through both paths");
  require(statx(world, "save", 0, STATX_BASIC_STATS, &extended) == 0 &&
      (extended.mask & STATX_BASIC_STATS) == STATX_BASIC_STATS &&
      extended.ino == by_path.ino && extended.size == 8, "statx supplies the same file information");
  require(access(path, 0) == 0 && faccessat(world, "save", 4, 0) == 0 &&
      faccessat(world, "save", 1, AT_SYMLINK_NOFOLLOW) == -1 && errno == EACCES,
      "check path and directory-relative access");
  require(statfs(path, &by_name) == 0 && fstatfs(world, &by_fd) == 0 &&
      by_name.type == by_fd.type && by_name.blocks == by_fd.blocks, "filesystem reports the same capacity by name and descriptor");
  require(lstat("/proc/self/exe", &link) == 0 && (link.mode & 0170000) == 0120000 &&
      stat("/proc/self/exe", &link) == 0 && (link.mode & 0170000) == 0100000, "inspect a link and its target");
  int fd = open("/proc/self/exe", O_PATH | O_NOFOLLOW);
  char bytes[32];
  require(fd >= 0 && readlinkat(fd, "", bytes, 5) == 5 && memcmp(bytes, "/sbin", 5) == 0 &&
      close(fd) == 0, "read the first five bytes of a link through its open descriptor");
  test_detail("ok: file metadata, access, symbolic links, and capacity checks agree");

  fd = openat(world, "save", O_RDONLY | O_CLOEXEC);
  require(fd >= 0, "open a save for descriptor checks");
  int copy = dup(fd);
  int bytes_left;
  require(copy >= 0 && dup2(copy, 20) == 20 && dup3(copy, 21, O_CLOEXEC) == 21 &&
      fcntl(copy, F_GETFD, 0L) == 0 && fcntl(21, F_GETFD, 0L) == FD_CLOEXEC,
      "duplicates keep separate close-on-exec flags");
  require(lseek(fd, 2, SEEK_SET) == 2 && read(20, bytes, 1) == 1 && bytes[0] == 'r' &&
      ioctl(21, FIONREAD, (long)&bytes_left) == 0 && bytes_left == 5, "duplicates share position and report unread data");
  test_detail("ok: duplicated handles share their read position and report bytes left");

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
  test_detail("ok: executing an open program preserves ordinary handles and closes flagged handles");

  int start = open(".", O_RDONLY | O_DIRECTORY);
  require(start >= 0 && fchdir(world) == 0 && getcwd(bytes, sizeof(bytes)) != NULL &&
      strlen(bytes) == sizeof("/tmp/fsdemo/world") - 1 && memcmp(bytes, "/tmp/fsdemo/world", sizeof("/tmp/fsdemo/world")) == 0,
      "change working directory through an open directory");
  fd = create_file(world, "scratch", "data", 4);
  require(rename("scratch", "resized") == 0 && truncate("resized", 2) == 0 && unlink("resized") == 0,
      "rename, truncate, and unlink through relative paths");
  expect_bytes(fd, "da", 2, NULL);
  require(close(fd) == 0 && fchdir(start) == 0 && close(start) == 0, "restore working directory after relative calls");
  test_detail("ok: a program can change folders and rename, truncate, and unlink by name");

  int null = open("/dev/null", O_RDWR);
  int zero = open("/dev/zero", O_RDONLY);
  require(null >= 0 && zero >= 0 && write(null, "x", 1) == 1 && read(null, bytes, 1) == 0 &&
      read(zero, bytes, 4) == 4 && memcmp(bytes, "\0\0\0\0", 4) == 0, "null discards bytes and zero supplies zeros");
  require(close(null) == 0 && close(zero) == 0, "close basic devices");
  test_detail("ok: /dev/null discards writes and /dev/zero returns zeros");
}

struct report {
  unsigned char worker;
  unsigned char won[ROUNDS];
};

static void wait_for_round(int gate, int reports) {
  char ready = 1;
  require(write(reports, &ready, 1) == 1 && read_exact(gate, &ready, 1), "wait at worker barrier");
}

static void stress_worker(int stage, int world, int id, int gate, int reports) {
  int append = openat(world, "append", O_WRONLY | O_APPEND);
  require(append >= 0, "open independent append descriptor");
  char pending[] = "worker0";
  pending[6] += id;
  static char record[RECORD_BYTES];
  memset(record, 'A' + id, sizeof(record));
  struct report report = {0};
  report.worker = id;
  for (int round = 0; round < ROUNDS; round++) {
    wait_for_round(gate, reports);
    record[0] = id;
    record[1] = round;
    require(write(append, record, sizeof(record)) == sizeof(record), "append a complete tagged record");

    int source = create_file(stage, pending, record + 2, 32);
    require(close(source) == 0 && renameat(stage, pending, world, "live") == 0, "publish complete replacement");
    int live = openat(world, "live", O_RDONLY);
    char contents[32];
    require(live >= 0 && read_exact(live, contents, sizeof(contents)) && close(live) == 0,
        "open live name during concurrent replacements");
    require(contents[0] >= 'A' && contents[0] < 'A' + WORKERS, "read a valid replacement tag");
    for (size_t i = 1; i < sizeof(contents); i++) {
      require(contents[i] == contents[0], "read an intact replacement");
    }

    char claim[8];
    claim_name(claim, round);
    wait_for_round(gate, reports);
    int won = openat(world, claim, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (won >= 0) {
      report.won[round] = 1;
      require(write(won, &report.worker, 1) == 1 && close(won) == 0, "record exclusive create winner");
    } else {
      require(errno == EEXIST, "lose exclusive create with EEXIST");
    }
  }
  require(close(gate) == 0 && close(append) == 0 && write(reports, &report, sizeof(report)) == sizeof(report),
      "send worker results");
  _exit(0);
}

static void check_appends(int world) {
  int fd = openat(world, "append", O_RDONLY);
  unsigned char seen[WORKERS][ROUNDS] = {{0}};
  static unsigned char record[RECORD_BYTES];
  require(fd >= 0, "open append results");
  for (int i = 0; i < WORKERS * ROUNDS; i++) {
    require(read_exact(fd, record, sizeof(record)), "read a complete appended record");
    unsigned worker = record[0];
    unsigned round = record[1];
    require(worker < WORKERS && round < ROUNDS && !seen[worker][round], "every append tag is valid and unique");
    seen[worker][round] = 1;
    for (size_t j = 2; j < sizeof(record); j++) require(record[j] == 'A' + worker, "append chunks did not interleave");
  }
  require(read(fd, record, 1) == 0 && close(fd) == 0, "exact number of append records");
}

static void stress(int stage, int world) {
  test_detail("[5/5] Start four workers for 32 rounds of appending, renaming, and exclusive creates.");
  struct statfs before, after;
  require(fsync(world) == 0 && fstatfs(world, &before) == 0, "record capacity before stress test");
  int append = create_file(world, "append", "", 0);
  require(close(append) == 0, "close empty append file");
  int gates[WORKERS][2], reports[2];
  require(pipe(reports) == 0, "make worker report pipe");
  for (int i = 0; i < WORKERS; i++) require(pipe(gates[i]) == 0, "make individual worker gate");
  int children[WORKERS];
  for (int i = 0; i < WORKERS; i++) {
    children[i] = fork();
    require(children[i] >= 0, "fork worker");
    if (children[i] == 0) {
      require(close(reports[0]) == 0, "close worker report reader");
      for (int j = 0; j < WORKERS; j++) {
        require(close(gates[j][1]) == 0, "close worker copy of gate writer");
        if (j != i) require(close(gates[j][0]) == 0, "close other workers' gate readers");
      }
      stress_worker(stage, world, i, gates[i][0], reports[1]);
    }
  }
  for (int i = 0; i < WORKERS; i++) require(close(gates[i][0]) == 0, "close parent copy of gate reader");
  require(close(reports[1]) == 0, "close parent report writer");
  const char start = 1;
  char ready[WORKERS];
  for (int round = 0; round < ROUNDS; round++) {
    for (int checkpoint = 0; checkpoint < 2; checkpoint++) {
      require(read_exact(reports[0], ready, sizeof(ready)), "wait for all workers at the barrier");
      for (int i = 0; i < WORKERS; i++) require(write(gates[i][1], &start, 1) == 1, "release worker");
    }
  }
  for (int i = 0; i < WORKERS; i++) require(close(gates[i][1]) == 0, "close worker gate");

  struct report result[WORKERS];
  for (int i = 0; i < WORKERS; i++) require(read_exact(reports[0], &result[i], sizeof(result[i])), "receive worker result");
  require(close(reports[0]) == 0, "close worker report pipe");
  for (int i = 0; i < WORKERS; i++) {
    int status;
    require(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0, "worker exited successfully");
  }
  check_appends(world);
  for (unsigned round = 0; round < ROUNDS; round++) {
    int winners = 0;
    unsigned char winner = WORKERS;
    for (int i = 0; i < WORKERS; i++) {
      if (result[i].won[round]) {
        winners++;
        winner = result[i].worker;
      }
    }
    require(winners == 1 && winner < WORKERS, "exactly one worker won exclusive create");
    char claim[8];
    claim_name(claim, round);
    int fd = openat(world, claim, O_RDONLY);
    unsigned char actual;
    require(fd >= 0 && read_exact(fd, &actual, 1) && actual == winner && close(fd) == 0 &&
        unlinkat(world, claim, 0) == 0, "winning file matches the worker report");
  }
  require(unlinkat(world, "append", 0) == 0 && unlinkat(world, "live", 0) == 0, "remove stress files");
  require(fsync(world) == 0 && fstatfs(world, &after) == 0 &&
      after.bfree == before.bfree && after.ffree == before.ffree, "blocks and inodes returned after cleanup");
  test_detail("ok: 4 workers appended 128 intact 8 KiB records");
  test_detail("ok: 128 cross-directory replacements stayed readable; 32 exclusive creates had one winner each");
  test_detail("ok: statfs free block and inode counts returned to their starting values");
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
  test_detail("ok: wrote and verified all 12 MiB on the larger ext2 image");
}

int main(int argc, char **argv) {
  if (argc == 2 && strlen(argv[1]) == sizeof("exec-check") - 1 &&
      memcmp(argv[1], "exec-check", sizeof("exec-check")) == 0) {
    require(fcntl(20, F_GETFD, 0L) == 0, "ordinary descriptor survived exec");
    require(fcntl(21, F_GETFD, 0L) == -1 && errno == EBADF, "flagged descriptor was closed on exec");
    expect_bytes(20, saved_world, sizeof(saved_world) - 1, NULL);
    return 0;
  }
  int world = open("/tmp/fsdemo/world", O_RDONLY | O_DIRECTORY);
  if (world >= 0) {
    check_save(world);
    puts("*** reboot check passed: saved world-v2 is still on disk");
    require(close(world) == 0, "close persisted world directory");
    return 0;
  }
  require(errno == ENOENT, "check for a saved demo");
  puts("*** filesystem demo on the course kernel");
  puts("Press Space to start recording mode. With automated input the demo runs straight through.");
  recording = wait_for_space();
  if (recording) puts("\033[2J\033[HSave replacement in /tmp/fsdemo\n");
  test_detail("Creating /tmp/fsdemo with staging and world directories.");
  require(mkdir("/tmp/fsdemo", 0755) == 0, "create demo directory under /tmp");
  int root = open("/tmp/fsdemo", O_RDONLY | O_DIRECTORY);
  require(root >= 0 && mkdirat(root, "stage", 0755) == 0 && mkdirat(root, "world", 0755) == 0,
      "create staging and world directories");
  int stage = openat(root, "stage", O_RDONLY | O_DIRECTORY);
  world = openat(root, "world", O_RDONLY | O_DIRECTORY);
  struct statfs capacity;
  require(stage >= 0 && world >= 0 && fstatfs(world, &capacity) == 0 && capacity.type == 0xef53 &&
      capacity.bsize == 4096 && capacity.blocks > capacity.bfree && capacity.bfree > 0, "read ext2 capacity");
  test_detail("ok: /tmp is writable and fstatfs reports ext2 capacity");
  demo_save(stage, world);
  if (recording) {
    puts("\nPress Space to run the remaining checks.");
    wait_for_space();
    puts("Running filesystem checks...");
  }
  demo_directories(stage, world);
  demo_pseudo_files(world);
  check_interfaces(world);
  stress(stage, world);
  if (capacity.bfree * capacity.bsize >= 16 * 1024 * 1024) check_large_file(world);
  require(close(stage) == 0 && rmdir("/tmp/fsdemo/stage") == 0 && fsync(root) == 0, "sync final demo tree");
  require(close(world) == 0 && close(root) == 0, "close demo directories");
  if (recording) {
    puts("\nPASS  Filesystem and device checks");
    puts("      128 appends, 128 replacements, 32 create races");
    puts("\nPress Space to exit.");
    wait_for_space();
  } else {
    puts("*** filesystem demo passed");
  }
  return 0;
}
