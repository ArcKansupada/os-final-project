#include "io/devices.h"

#include "async/spin_lock.h"
#include "filesystem/vfs.h"
#include "machine/machine.h"
#include "memory/vmm.h"
#include "system_main.h"

namespace {

SpinLock random_lock;
uint64_t random_state[4];
bool random_seeded = false;

uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

uint64_t splitmix64(uint64_t &x) {
  uint64_t z = (x += 0x9e3779b97f4a7c15ull);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

uint64_t xoshiro_next() {
  uint64_t *s = random_state;
  uint64_t result = rotl(s[1] * 5, 7) * 9;
  uint64_t t = s[1] << 17;
  s[2] ^= s[0];
  s[3] ^= s[1];
  s[1] ^= s[2];
  s[0] ^= s[3];
  s[2] ^= t;
  s[3] = rotl(s[3], 45);
  return result;
}

void seed_random() {
  uint64_t x = rdtsc() ^ (uint64_t(Sys::unix_time()) << 32);
  for (auto &word : random_state) word = splitmix64(x);
  random_seeded = true;
}

class RandomFile : public vfs::DeviceFile {
public:
  using DeviceFile::DeviceFile;

  bool fill_reads() const override { return true; }
  sync<int64_t> read(char *buf, uint64_t len) override {
    devices::random_bytes(buf, len);
    co_return len;
  }
  sync<int64_t> write(const char *, uint64_t len) override { co_return len; }
  sync<int64_t> pread(char *buf, uint64_t len, uint64_t) override {
    devices::random_bytes(buf, len);
    co_return len;
  }
  sync<int64_t> pwrite(const char *, uint64_t len, uint64_t) override { co_return len; }
};

class NullFile : public vfs::DeviceFile {
public:
  using DeviceFile::DeviceFile;

  sync<int64_t> read(char *, uint64_t) override { co_return 0; }
  sync<int64_t> write(const char *, uint64_t len) override { co_return len; }
  sync<int64_t> pread(char *, uint64_t, uint64_t) override { co_return 0; }
  sync<int64_t> pwrite(const char *, uint64_t len, uint64_t) override { co_return len; }
};

class ZeroFile : public vfs::DeviceFile {
public:
  using DeviceFile::DeviceFile;

  bool fill_reads() const override { return true; }
  sync<int64_t> read(char *buf, uint64_t len) override {
    memset(buf, 0, len);
    co_return len;
  }
  sync<int64_t> write(const char *, uint64_t len) override { co_return len; }
  sync<int64_t> pread(char *buf, uint64_t len, uint64_t) override {
    memset(buf, 0, len);
    co_return len;
  }
  sync<int64_t> pwrite(const char *, uint64_t len, uint64_t) override { co_return len; }
  sync<int64_t> mmap(void *addr, uint64_t length, int prot, int flags, uint64_t) override {
    void *p = co_await VMM::mmap(addr, length, prot, flags | VMM::MAP_ANONYMOUS, StrongRef<Node>{}, 0);
    if (p == VMM::MAP_FAILED) co_return Syscall::EINVAL;
    co_return (int64_t)(uintptr_t)p;
  }
};

template <typename T>
StrongRef<impl::OpenFile> opener(const vfs::CharDevice &device, bool rd, bool wr, uint32_t status) {
  return StrongRef<impl::OpenFile>{new T(device, rd, wr, status)};
}

}

void devices::random_bytes(void *buf, uint64_t len) {
  LockGuard g{random_lock};
  if (!random_seeded) seed_random();
  auto *out = (uint8_t *)buf;
  while (len > 0) {
    uint64_t word = xoshiro_next();
    uint64_t n = len < sizeof(word) ? len : sizeof(word);
    memcpy(out, &word, n);
    out += n;
    len -= n;
  }
}

void devices::init() {
  vfs::add_device("null", 0666, 1, 3, opener<NullFile>);
  vfs::add_device("zero", 0666, 1, 5, opener<ZeroFile>);
  vfs::add_device("random", 0666, 1, 8, opener<RandomFile>);
  vfs::add_device("urandom", 0666, 1, 9, opener<RandomFile>);
}