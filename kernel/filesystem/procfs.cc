#include "filesystem/procfs.h"

#include "async/mutex.h"
#include "filesystem/vfs.h"
#include "memory/vmm.h"
#include "structures/pcb.h"

namespace {

template <typename T, typename... Args>
StrongRef<vfs::PseudoNode> make(T *&raw, Args &&...args) {
  raw = new T(static_cast<Args &&>(args)...);
  StrongRef<vfs::PseudoNode> ref{static_cast<vfs::PseudoNode *>(raw)};
  raw->self = WeakRef<vfs::PseudoNode>{ref};
  return ref;
}

class Text {
  char *data = nullptr;
  uint64_t size = 0, capacity = 0, line_start = 0;

public:
  ~Text() { delete[] data; }

  void add(const char *s, uint64_t n) {
    if (size + n > capacity) {
      uint64_t bigger = capacity ? capacity * 2 : 1024;
      while (bigger < size + n) bigger *= 2;
      char *grown = new char[bigger];
      if (size) memcpy(grown, data, size);
      delete[] data;
      data = grown;
      capacity = bigger;
    }
    memcpy(data + size, s, n);
    size += n;
    if (n && s[n - 1] == '\n') line_start = size;
  }
  void add(const char *s) { add(s, strlen(s)); }
  void hex(uint64_t v, int width) {
    char digits[16];
    int n = 0;
    do {
      digits[n++] = "0123456789abcdef"[v & 15];
      v >>= 4;
    } while (v || n < width);
    while (n) add(&digits[--n], 1);
  }
  void dec(uint64_t v) {
    char digits[20];
    int n = 0;
    do {
      digits[n++] = '0' + v % 10;
      v /= 10;
    } while (v);
    while (n) add(&digits[--n], 1);
  }
  void pad_to(uint64_t column) {
    while (size - line_start < column) add(" ", 1);
  }
  char *take(uint64_t &n) {
    n = size;
    char *out = data;
    data = nullptr;
    size = capacity = line_start = 0;
    return out;
  }
};

class TextFile : public impl::OpenFile {
  char *const data;
  const uint64_t size;
  const uint64_t ino;
  Mutex<uint64_t> cursor{0};

  uint64_t copy(char *buf, uint64_t len, uint64_t offset) {
    if (offset >= size) return 0;
    uint64_t n = len < size - offset ? len : size - offset;
    memcpy(buf, data + offset, n);
    return n;
  }

public:
  TextFile(char *data, uint64_t size, uint64_t ino, uint32_t status)
      : OpenFile(true, false, status), data(data), size(size), ino(ino) {}
  ~TextFile() override { delete[] data; }

  bool fill_reads() const override { return true; }
  uint32_t mode() const override { return Syscall::S_IFREG | 0444; }

  sync<int64_t> read(char *buf, uint64_t len) override {
    auto proof = co_await cursor;
    uint64_t n = copy(buf, len, proof.data());
    proof.data() += n;
    co_return n;
  }
  sync<int64_t> pread(char *buf, uint64_t len, uint64_t offset) override { co_return copy(buf, len, offset); }
  sync<int64_t> seek(int64_t offset, uint64_t whence) override {
    auto proof = co_await cursor;
    int64_t base = whence == Syscall::SEEK_SET ? 0
                 : whence == Syscall::SEEK_CUR ? int64_t(proof.data())
                 : whence == Syscall::SEEK_END ? int64_t(size)
                 : -1;
    if (base < 0) co_return Syscall::EINVAL;
    int64_t target;
    if (__builtin_add_overflow(base, offset, &target)) co_return Syscall::EOVERFLOW;
    if (target < 0) co_return Syscall::EINVAL;
    proof.data() = target;
    co_return target;
  }
  sync<int64_t> stat(impl::FileStat &out) override {
    out = impl::FileStat{};
    out.dev = vfs::PSEUDO_DEV;
    out.ino = ino;
    out.mode = mode();
    out.blksize = FRAME_SIZE;
    co_return 0;
  }
};

class SelfChild : public vfs::PseudoNode {
protected:
  const WeakRef<impl::PCB> process;
  const StrongRef<vfs::PseudoNode> owner;

public:
  SelfChild(uint32_t mode, const char *name, WeakRef<impl::PCB> process, StrongRef<vfs::PseudoNode> owner)
      : PseudoNode(mode, name), process(process), owner(owner) {}
};

class ExeLink : public SelfChild {
public:
  ExeLink(WeakRef<impl::PCB> process, StrongRef<vfs::PseudoNode> owner)
      : SelfChild(Syscall::S_IFLNK | 0777, "exe", process, owner) {}

  sync<int64_t> readlink(char *buf, uint64_t len) override {
    StrongRef<impl::PCB> p{process};
    if (p == nullptr) co_return Syscall::ENOENT;
    auto exe = p->get_exe();
    if (exe == nullptr) co_return Syscall::ENOENT;
    co_return co_await vfs::path_of(vfs::Location{exe, {}}, buf, len);
  }
};

class MapsFile : public SelfChild {
public:
  MapsFile(WeakRef<impl::PCB> process, StrongRef<vfs::PseudoNode> owner)
      : SelfChild(Syscall::S_IFREG | 0444, "maps", process, owner) {}

  sync<int64_t> open(bool, bool wr, uint32_t status, StrongRef<impl::OpenFile> &out) override {
    if (wr) co_return Syscall::EACCES;
    StrongRef<impl::PCB> p{process};
    if (p == nullptr) co_return Syscall::ENOENT;

    Text text;
    struct PathBuffer {
      char *p = new char[vfs::PATH_MAX];
      ~PathBuffer() { delete[] p; }
    } path;
    {
      auto mapping = co_await p->as->vma_list_lock;
      for (auto *area = p->as->memory_areas; area != nullptr; area = area->next) {
        if (area->free) continue;
        text.hex(area->base << LOG_FRAME_SIZE, 8);
        text.add("-");
        text.hex((area->base + area->length) << LOG_FRAME_SIZE, 8);
        char perms[] = {area->prot & VMM::PROT_READ ? 'r' : '-', area->prot & VMM::PROT_WRITE ? 'w' : '-',
                        area->prot & VMM::PROT_EXEC ? 'x' : '-', area->flags & VMM::MAP_SHARED ? 's' : 'p',
                        ' '};
        text.add(" ");
        text.add(perms, sizeof(perms));
        if (area->file != nullptr) {
          text.hex(area->offset, 8);
          text.add(" 00:01 ");
          text.dec(area->file->number);
          text.pad_to(73);
          int64_t n = co_await vfs::path_of(vfs::Location{area->file, {}}, path.p, vfs::PATH_MAX);
          if (n > 0) text.add(path.p, n);
        } else {
          text.hex(0, 8);
          text.add(" 00:00 0");
        }
        text.add("\n");
      }
    }
    uint64_t size;
    char *data = text.take(size);
    out = StrongRef<impl::OpenFile>{new TextFile(data, size, ino, status)};
    co_return 0;
  }
};

class SelfDir : public vfs::PseudoDir {
  const WeakRef<impl::PCB> process;

  StrongRef<vfs::PseudoNode> child(uint64_t index) {
    StrongRef<vfs::PseudoNode> me{self};
    StrongRef<vfs::PseudoNode> made{};
    if (index == 0) {
      ExeLink *raw;
      made = make(raw, process, me);
      raw->parent = this;
    } else if (index == 1) {
      MapsFile *raw;
      made = make(raw, process, me);
      raw->parent = this;
    }
    return made;
  }

public:
  explicit SelfDir(WeakRef<impl::PCB> process) : PseudoDir("self", 0555), process(process) {}

  StrongRef<vfs::PseudoNode> bind(impl::PCB *looker) override {
    if (looker == nullptr) return StrongRef<vfs::PseudoNode>{self};
    SelfDir *raw;
    auto bound = make(raw, looker->self);
    raw->parent = parent;
    return bound;
  }

  StrongRef<vfs::PseudoNode> at(uint64_t index) override { return child(index); }

  sync<StrongRef<vfs::PseudoNode>> lookup(const char *name, impl::PCB *) override {
    for (uint64_t i = 0;; i++) {
      auto node = child(i);
      if (node == nullptr || strcmp_equal(node->name, name)) co_return node;
    }
  }

  static bool strcmp_equal(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
  }
};

}

void procfs::init() {
  SelfDir *raw;
  auto self = make(raw, WeakRef<impl::PCB>{});
  vfs::proc()->add(self, raw);
}
