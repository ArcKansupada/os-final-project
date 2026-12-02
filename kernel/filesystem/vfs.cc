#include "filesystem/vfs.h"

#include <utility>

#include "kernel_main.h"
#include "memory/vmm.h"
#include "structures/pcb.h"

namespace vfs {

namespace {

uint64_t next_ino = 1;

constexpr int MAX_MOUNTS = 8;
StrongRef<PseudoNode> mounts[MAX_MOUNTS];
int mount_count = 0;
SpinLock mount_lock;

PseudoDir *dev_dir = nullptr;
PseudoDir *proc_dir = nullptr;

bool streq(const char *a, const char *b) {
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}

uint64_t length(const char *s) {
  uint64_t n = 0;
  while (s[n]) n++;
  return n;
}

StrongRef<PseudoNode> mounted(const char *name) {
  LockGuard g{mount_lock};
  for (int i = 0; i < mount_count; i++) {
    if (streq(mounts[i]->name, name)) return mounts[i];
  }
  return {};
}

bool is_root(const StrongRef<Node> &node) { return node->number == impl::fs->root->number; }

template <typename T, typename... Args>
StrongRef<PseudoNode> make(T *&raw, Args &&...args) {
  raw = new T(std::forward<Args>(args)...);
  StrongRef<PseudoNode> ref{static_cast<PseudoNode *>(raw)};
  raw->self = WeakRef<PseudoNode>{ref};
  return ref;
}

sync<Location> parent_of(const Location &at) {
  if (at.node != nullptr) {
    if (is_root(at.node)) co_return root();
    auto up = co_await impl::fs->find(at.node, "..", false);
    if (up.error) co_return root();
    co_return Location{up.file, {}};
  }
  if (at.pseudo->parent == nullptr) co_return root();
  co_return Location{{}, StrongRef<PseudoNode>{at.pseudo->parent->self}};
}

sync<Location> lookup_child(const Location &at, const char *name, impl::PCB *process) {
  if (at.node != nullptr) {
    if (is_root(at.node)) {
      auto top = mounted(name);
      if (top != nullptr) co_return Location{{}, top};
    }
    auto directory = co_await at.node->dir_lock;
    auto entry = co_await at.node->find_entry_inode(name);
    if (entry == nullptr) co_return Location{};
    auto child = co_await impl::fs->get_node(entry->inode);
    child->parent_hint = at.node->number;
    co_return Location{child, {}};
  }
  co_return Location{{}, co_await at.pseudo->lookup(name, process)};
}

sync<int64_t> read_link(const Location &at, char *buf, uint64_t size) {
  if (at.pseudo != nullptr) co_return co_await at.pseudo->readlink(buf, size);
  uint32_t n = co_await at.node->size_in_bytes();
  if (n > size) co_return Syscall::ENAMETOOLONG;
  co_await at.node->get_symbol(buf);
  co_return n;
}

struct Dirent64 {
  uint64_t ino;
  int64_t next;
  uint16_t length;
  uint8_t type;
  char name[NAME_MAX + 6];
};

static_assert(offsetof(Dirent64, name) == 19 && sizeof(Dirent64) == 280);

struct DirectoryOutput {
  char *buf;
  uint64_t size;
  uint64_t written = 0;
  int64_t error = 0;

  bool add(uint64_t ino, uint64_t next, uint8_t type, const char *name, uint64_t length) {
    uint64_t record_size = (offsetof(Dirent64, name) + length + 1 + 7) & ~uint64_t{7};
    if (record_size > size - written) {
      error = Syscall::EINVAL;
      return false;
    }
    Dirent64 record{};
    record.ino = ino;
    record.next = next;
    record.length = record_size;
    record.type = type;
    memcpy(record.name, name, length);
    if (!Syscall::copy_to_user(buf + written, &record, record_size)) {
      error = Syscall::EFAULT;
      return false;
    }
    written += record_size;
    return true;
  }

  int64_t result() const {
    if (written != 0) return written;
    return error;
  }
};

class PathFile : public impl::OpenFile {
  Location location;
  uint32_t flags;

public:
  PathFile(const Location &at, uint32_t flags) : OpenFile(false, false), location(at), flags(flags) {}

  uint32_t get_fl() const override { return flags; }
  StrongRef<Node> node() override { return location.node; }
  StrongRef<PseudoNode> pseudo() override { return location.pseudo; }
  sync<int64_t> stat(impl::FileStat &out) override { co_return co_await vfs::stat(location, out); }
};

struct PathBuffers {
  char *path = new char[PATH_MAX + 1];
  char *next = new char[PATH_MAX + 1];
  char *link = new char[PATH_MAX + 1];
  ~PathBuffers() {
    delete[] path;
    delete[] next;
    delete[] link;
  }
};

sync<int64_t> walk(impl::PCB *process, Location cur, const char *path, uint32_t flags, Lookup &out) {
  uint64_t len = length(path);
  if (len > PATH_MAX) co_return Syscall::ENAMETOOLONG;

  PathBuffers bufs;
  memcpy(bufs.path, path, len + 1);
  char *p = bufs.path;
  uint32_t links = 0;

  while (true) {
    if (*p == '/') {
      cur = root();
      while (*p == '/') p++;
    }
    if (*p == '\0') {
      out.found = cur;
      out.parent = cur;
      co_return 0;
    }
    if (!co_await is_dir(cur)) co_return Syscall::ENOTDIR;

    char *end = p;
    while (*end && *end != '/') end++;
    uint64_t n = end - p;
    if (n > NAME_MAX) co_return Syscall::ENAMETOOLONG;
    char name[NAME_MAX + 1];
    memcpy(name, p, n);
    name[n] = '\0';

    char *rest = end;
    while (*rest == '/') rest++;
    bool last = *rest == '\0';
    bool slash = *end == '/';

    Location child;
    if (streq(name, ".")) child = cur;
    else if (streq(name, "..")) child = co_await parent_of(cur);
    else child = co_await lookup_child(cur, name, process);

    if (child.empty()) {
      if (last) {
        out.parent = cur;
        memcpy(out.name, name, n + 1);
        out.must_be_dir = slash;
      }
      co_return Syscall::ENOENT;
    }

    if (co_await is_symlink(child) && (!last || slash || (flags & FOLLOW))) {
      if (++links > MAX_SYMLINKS) co_return Syscall::ELOOP;
      int64_t target = co_await read_link(child, bufs.link, PATH_MAX);
      if (target < 0) co_return target;
      if (target == 0) co_return Syscall::ENOENT;
      uint64_t rest_len = length(rest);
      uint64_t total = target + (slash ? 1 + rest_len : 0);
      if (total > PATH_MAX) co_return Syscall::ENAMETOOLONG;
      memcpy(bufs.next, bufs.link, target);
      uint64_t pos = target;
      if (slash) {
        bufs.next[pos++] = '/';
        memcpy(bufs.next + pos, rest, rest_len);
        pos += rest_len;
      }
      bufs.next[pos] = '\0';
      std::swap(bufs.path, bufs.next);
      p = bufs.path;
      continue;
    }

    if (last) {
      if (slash && !co_await is_dir(child)) co_return Syscall::ENOTDIR;
      out.found = child;
      out.parent = cur;
      memcpy(out.name, name, n + 1);
      out.must_be_dir = slash;
      co_return 0;
    }

    cur = child;
    p = rest;
  }
}

}

PseudoNode::PseudoNode(uint32_t mode, const char *name)
    : mode(mode), ino(__atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED)), name(name) {}

sync<StrongRef<PseudoNode>> PseudoNode::lookup(const char *, impl::PCB *) { co_return StrongRef<PseudoNode>{}; }

StrongRef<PseudoNode> PseudoNode::bind(impl::PCB *) { return StrongRef<PseudoNode>{self}; }

StrongRef<PseudoNode> PseudoNode::at(uint64_t) { return {}; }

sync<int64_t> PseudoNode::open(bool, bool, uint32_t, StrongRef<impl::OpenFile> &) { co_return Syscall::ENXIO; }

sync<int64_t> PseudoNode::readlink(char *, uint64_t) { co_return Syscall::EINVAL; }

sync<int64_t> PseudoNode::stat(impl::FileStat &out) {
  out = impl::FileStat{};
  out.dev = PSEUDO_DEV;
  out.ino = ino;
  out.mode = mode;
  out.nlink = is_dir() ? 2 : 1;
  out.blksize = FRAME_SIZE;
  co_return 0;
}

int64_t PseudoNode::path(char *buf, uint64_t size) const {
  constexpr int MAX_DEPTH = 32;
  const PseudoNode *chain[MAX_DEPTH];
  int depth = 0;
  for (const PseudoNode *node = this; node != nullptr; node = node->parent) {
    if (depth == MAX_DEPTH) return Syscall::ENAMETOOLONG;
    chain[depth++] = node;
  }
  uint64_t pos = 0;
  for (int i = depth - 1; i >= 0; i--) {
    uint64_t n = length(chain[i]->name);
    if (pos + 1 + n + 1 > size) return Syscall::ERANGE;
    buf[pos++] = '/';
    memcpy(buf + pos, chain[i]->name, n);
    pos += n;
  }
  buf[pos] = '\0';
  return pos;
}

PseudoDir::PseudoDir(const char *name, uint32_t perms) : PseudoNode(Syscall::S_IFDIR | perms, name) {}

PseudoDir::~PseudoDir() {
  while (head) {
    auto *entry = head;
    head = head->next;
    delete entry;
  }
}

bool PseudoDir::add(StrongRef<PseudoNode> node, PseudoNode *raw) {
  LockGuard g{lock};
  for (auto *e = head; e; e = e->next) {
    if (streq(e->node->name, raw->name)) return false;
  }
  raw->parent = this;
  auto *entry = new Entry{node, nullptr};
  if (tail) tail->next = entry;
  else head = entry;
  tail = entry;
  return true;
}

StrongRef<PseudoNode> PseudoDir::at(uint64_t index) {
  LockGuard g{lock};
  for (auto *e = head; e; e = e->next) {
    if (index-- == 0) return e->node;
  }
  return {};
}

sync<StrongRef<PseudoNode>> PseudoDir::lookup(const char *name, impl::PCB *process) {
  StrongRef<PseudoNode> found{};
  {
    LockGuard g{lock};
    for (auto *e = head; e; e = e->next) {
      if (streq(e->node->name, name)) {
        found = e->node;
        break;
      }
    }
  }
  if (found != nullptr) found = found->bind(process);
  co_return found;
}

sync<int64_t> PseudoDir::stat(impl::FileStat &out) {
  co_await PseudoNode::stat(out);
  co_return 0;
}

sync<int64_t> CharDevice::open(bool rd, bool wr, uint32_t status, StrongRef<impl::OpenFile> &out) {
  out = opener(*this, rd, wr, status);
  co_return out == nullptr ? Syscall::ENOMEM : 0;
}

sync<int64_t> CharDevice::stat(impl::FileStat &out) {
  co_await PseudoNode::stat(out);
  out.rdev = makedev(major, minor);
  co_return 0;
}

DeviceFile::DeviceFile(const CharDevice &device, bool rd, bool wr, uint32_t status)
    : OpenFile(rd, wr, status), device_mode(device.mode), device_ino(device.ino),
      rdev(makedev(device.major, device.minor)) {}

sync<int64_t> DeviceFile::seek(int64_t, uint64_t) { co_return 0; }

sync<int64_t> DeviceFile::stat(impl::FileStat &out) {
  out = impl::FileStat{};
  out.dev = PSEUDO_DEV;
  out.ino = device_ino;
  out.mode = device_mode;
  out.rdev = rdev;
  out.blksize = FRAME_SIZE;
  co_return 0;
}

sync<int64_t> PseudoDirFile::read(char *, uint64_t) { co_return Syscall::EISDIR; }

sync<int64_t> PseudoDirFile::seek(int64_t offset, uint64_t whence) {
  auto proof = co_await cursor;
  if (whence == Syscall::SEEK_CUR) {
    if (__builtin_add_overflow(int64_t(proof.data()), offset, &offset)) co_return Syscall::EOVERFLOW;
  } else if (whence != Syscall::SEEK_SET) {
    co_return Syscall::EINVAL;
  }
  if (offset < 0) co_return Syscall::EINVAL;
  proof.data() = offset;
  co_return offset;
}

sync<int64_t> PseudoDirFile::getdents(char *buf, uint64_t len) {
  auto proof = co_await cursor;
  co_return co_await vfs::getdents(Location{{}, dir}, proof.data(), buf, len);
}

sync<int64_t> PseudoDirFile::stat(impl::FileStat &out) { co_return co_await dir->stat(out); }

Location root() { return Location{impl::fs->root, {}}; }

bool mount(StrongRef<PseudoNode> top) {
  LockGuard g{mount_lock};
  if (mount_count == MAX_MOUNTS) return false;
  for (int i = 0; i < mount_count; i++) {
    if (streq(mounts[i]->name, top->name)) return false;
  }
  mounts[mount_count++] = top;
  return true;
}

void init() {
  mount(make(dev_dir, "dev", 0755u));
  mount(make(proc_dir, "proc", 0555u));
}

PseudoDir *dev() { return dev_dir; }
PseudoDir *proc() { return proc_dir; }

bool add_device(const char *name, uint32_t perms, uint32_t major, uint32_t minor, CharDevice::Opener opener) {
  CharDevice *raw;
  auto node = make(raw, name, perms, major, minor, opener);
  return dev_dir->add(node, raw);
}

uint64_t makedev(uint32_t major, uint32_t minor) {
  uint64_t ma = major, mi = minor;
  return ((ma & 0xfffff000ull) << 32) | ((ma & 0xfffull) << 8) | ((mi & 0xffffff00ull) << 12) | (mi & 0xffull);
}

sync<bool> is_dir(const Location &at) {
  if (at.pseudo != nullptr) co_return at.pseudo->is_dir();
  if (at.node == nullptr) co_return false;
  co_return co_await at.node->is_dir();
}

sync<bool> is_symlink(const Location &at) {
  if (at.pseudo != nullptr) co_return at.pseudo->is_symlink();
  if (at.node == nullptr) co_return false;
  co_return co_await at.node->is_symlink();
}

sync<bool> is_file(const Location &at) {
  if (at.pseudo != nullptr || at.node == nullptr) co_return false;
  co_return co_await at.node->is_file();
}

sync<int64_t> resolve(impl::PCB *process, uint64_t dirfd, const char *path, uint32_t flags, Lookup &out) {
  Location start{};
  if (path[0] != '/') {
    if (dirfd == Syscall::AT_FDCWD) {
      start = process->get_cwd();
    } else {
      auto file = process->fd_table.get(dirfd);
      if (file == nullptr) co_return Syscall::EBADF;
      start = Location{file->node(), file->pseudo()};
      if (path[0] == '\0') {
        if (!(flags & EMPTY_PATH)) co_return Syscall::ENOENT;
        out.file = file;
        out.found = start;
        co_return 0;
      }
      if (start.empty()) co_return Syscall::ENOTDIR;
    }
    if (path[0] == '\0') {
      if (!(flags & EMPTY_PATH)) co_return Syscall::ENOENT;
      out.found = start;
      co_return 0;
    }
  }
  co_return co_await walk(process, start, path, flags, out);
}

sync<int64_t> open(const Location &at, uint64_t flags, StrongRef<impl::OpenFile> &out) {
  bool rd = (flags & Syscall::O_ACCMODE) != Syscall::O_WRONLY;
  bool wr = (flags & Syscall::O_ACCMODE) != Syscall::O_RDONLY;
  uint32_t status = flags & Syscall::O_STATUS_FLAGS;
  bool dir = co_await is_dir(at);

  if ((flags & Syscall::O_DIRECTORY) && !dir) co_return Syscall::ENOTDIR;
  if (flags & Syscall::O_PATH) {
    out = StrongRef<impl::OpenFile>{new PathFile(at, flags &
      (Syscall::O_PATH | Syscall::O_NOFOLLOW | Syscall::O_DIRECTORY))};
    co_return 0;
  }
  if (dir && wr) co_return Syscall::EISDIR;

  if (at.node != nullptr) {
    if ((flags & Syscall::O_TRUNC) && !dir) co_await VMM::truncate_file(at.node, 0);
    out = StrongRef<impl::OpenFile>{new impl::SeekingFile(at.node, rd, wr, status)};
    co_return 0;
  }
  if (dir) {
    out = StrongRef<impl::OpenFile>{new PseudoDirFile(at.pseudo, status)};
    co_return 0;
  }
  co_return co_await at.pseudo->open(rd, wr, status, out);
}

sync<int64_t> stat(const Location &at, impl::FileStat &out) {
  if (at.pseudo != nullptr) co_return co_await at.pseudo->stat(out);
  if (at.node == nullptr) co_return Syscall::ENOENT;
  auto proof = co_await at.node->inode.readonly();
  const Ext2Inode &inode = proof.data();
  out = impl::FileStat{};
  out.dev = 1;
  out.ino = at.node->number;
  out.nlink = inode.links_count;
  out.mode = inode.mode;
  out.uid = inode.uid;
  out.gid = inode.gid;
  out.size = inode.size_low;
  out.blksize = at.node->block_size;
  out.blocks = inode.sectors;
  out.atime = inode.atime;
  out.mtime = inode.mtime;
  out.ctime = inode.ctime;
  co_return 0;
}

sync<int64_t> readlink(const Location &at, char *buf, uint64_t size) {
  if (!co_await is_symlink(at)) co_return Syscall::EINVAL;
  co_return co_await read_link(at, buf, size);
}

sync<int64_t> getdents(const Location &at, uint64_t &cursor, char *buf, uint64_t size) {
  if (!co_await is_dir(at)) co_return Syscall::ENOTDIR;
  DirectoryOutput output{buf, size};
  if (at.pseudo != nullptr) {
    if (cursor == 0) {
      if (!output.add(at.pseudo->ino, 1, Syscall::S_IFDIR >> 12, ".", 1)) co_return output.result();
      cursor++;
    }
    if (cursor == 1) {
      auto parent = co_await parent_of(at);
      uint64_t ino;
      if (parent.pseudo != nullptr) ino = parent.pseudo->ino;
      else ino = parent.node->number;
      if (!output.add(ino, 2, Syscall::S_IFDIR >> 12, "..", 2)) co_return output.result();
      cursor++;
    }
    while (true) {
      auto child = at.pseudo->at(cursor - 2);
      if (child == nullptr) break;
      if (!output.add(child->ino, cursor + 1, child->mode >> 12, child->name, length(child->name))) break;
      cursor++;
    }
    co_return output.result();
  }

  auto directory = co_await at.node->dir_lock;
  bool root_directory = is_root(at.node);
  uint64_t disk_size = co_await at.node->size_in_bytes();
  if (cursor < disk_size) {
    bool has_file_type = co_await at.node->ext2->directory_types();
    constexpr uint8_t disk_types[] = {0, 8, 4, 2, 6, 1, 12, 10};
    co_await at.node->entry_it([&](DirectoryEntryHeader *entry, uint32_t offset) {
      uint64_t next = uint64_t(offset) + entry->size;
      if (entry->inode != 0) {
        const char *name = (const char *)(entry + 1);
        uint64_t ino = entry->inode;
        uint8_t type = 0;
        if (has_file_type && entry->type_or_name_length_high < sizeof(disk_types)) {
          type = disk_types[entry->type_or_name_length_high];
        }
        if (root_directory) {
          char terminated[NAME_MAX + 1]{};
          memcpy(terminated, name, entry->name_length_low);
          if (auto top = mounted(terminated); top != nullptr) {
            ino = top->ino;
            type = top->mode >> 12;
          }
        }
        if (!output.add(ino, next, type, name, entry->name_length_low)) return true;
      }
      cursor = next;
      return false;
    }, cursor);
    if (output.error != 0) co_return output.result();
    cursor = disk_size;
  }
  if (root_directory) {
    while (cursor - disk_size < MAX_MOUNTS) {
      StrongRef<PseudoNode> top;
      {
        LockGuard lock{mount_lock};
        uint64_t index = cursor - disk_size;
        if (index >= uint64_t(mount_count)) break;
        top = mounts[index];
      }
      if (co_await at.node->find_entry_inode(top->name) == nullptr) {
        if (!output.add(top->ino, cursor + 1, top->mode >> 12, top->name, length(top->name))) break;
      }
      cursor++;
    }
  }
  co_return output.result();
}

sync<int64_t> path_of(const Location &at, char *buf, uint64_t size) {
  if (at.pseudo != nullptr) co_return at.pseudo->path(buf, size);

  if (!co_await at.node->is_dir()) {
    uint32_t hint = at.node->parent_hint;
    if (hint == 0) co_return Syscall::ENOENT;
    auto parent = co_await impl::fs->get_node(hint);
    if (!co_await parent->is_dir() || co_await parent->n_links() == 0) co_return Syscall::ENOENT;
    StrongRef<DirectoryEntryHeader> entry{};
    {
      auto directory = co_await parent->dir_lock;
      entry = co_await parent->entry_it([number = at.node->number](DirectoryEntryHeader *e, uint32_t) {
        return e->inode == number;
      });
    }
    if (entry == nullptr) co_return Syscall::ENOENT;
    int64_t n = co_await path_of(Location{parent, {}}, buf, size);
    if (n < 0) co_return n;
    uint64_t pos = n == 1 ? 0 : n;
    uint64_t name_length = entry->name_length_low;
    if (pos + 1 + name_length + 1 > size) co_return Syscall::ERANGE;
    buf[pos++] = '/';
    memcpy(buf + pos, entry.operator->() + 1, name_length);
    pos += name_length;
    buf[pos] = '\0';
    co_return pos;
  }

  struct Heap {
    char *p = new char[PATH_MAX];
    ~Heap() { delete[] p; }
  } heap;
  char *path = heap.p;
  uint64_t pos = PATH_MAX - 1;
  path[pos] = '\0';
  auto dir = at.node;
  while (!is_root(dir)) {
    auto parent = co_await impl::fs->find(dir, "..", false);
    if (parent.error) co_return parent.error;
    auto entry = co_await parent.file->entry_it([number = dir->number](DirectoryEntryHeader *e, uint32_t) {
      return e->inode == number;
    });
    if (entry == nullptr) co_return Syscall::ENOENT;
    uint64_t n = entry->name_length_low;
    if (pos < n + 1) co_return Syscall::ENAMETOOLONG;
    pos -= n;
    memcpy(path + pos, entry.operator->() + 1, n);
    path[--pos] = '/';
    dir = parent.file;
  }
  if (pos == PATH_MAX - 1) path[--pos] = '/';
  uint64_t n = PATH_MAX - 1 - pos;
  if (n + 1 > size) co_return Syscall::ERANGE;
  memcpy(buf, path + pos, n + 1);
  co_return n;
}

}
