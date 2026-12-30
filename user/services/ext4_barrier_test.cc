// QEMU-only test of ext4d's transaction and replay code. The fixture is
// read-only; only the simulated disk below sees writes or injected errors.
#include "fs/ext4.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
constexpr size_t kBlock = EXT4_DEFAULT_BLOCK_SIZE;
constexpr size_t kSize = 4 * 1024 * 1024;
constexpr unsigned kCommit = 4;
constexpr unsigned kCheckpoint = 5;
constexpr unsigned kClean = 6;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      fprintf(stderr, "ext4 barrier test: line %d: %s\n", __LINE__, #cond); \
      exit(1);                                                             \
    }                                                                      \
  } while (0)

enum class Persist { None, FirstBlock, All };

// Reads include pending writes. Only durable_ survives a simulated power
// cut. A failed flush may have persisted none, some, or all of its writes.
class Disk final : public BlockDevice {
 public:
  explicit Disk(const Bytes& image, unsigned fail = 0,
                Persist persist = Persist::None)
      : durable_(image), live_(image), fail_(fail), persist_(persist) {}

  uint32_t block_count() const override { return kSize / BLOCK_SIZE; }
  KStatus read(uint32_t sector, std::span<uint8_t> out) override {
    CHECK(out.size() == BLOCK_SIZE);
    return read_sectors(sector, 1, out.data());
  }
  KStatus write(uint32_t sector, std::span<const uint8_t> in) override {
    CHECK(in.size() == BLOCK_SIZE);
    return write_sectors(sector, 1, in.data());
  }
  KStatus read_sectors(uint32_t sector, uint32_t count, void* out) override {
    CHECK(sector <= block_count() && count <= block_count() - sector);
    memcpy(out, live_.data() + sector * BLOCK_SIZE, count * BLOCK_SIZE);
    return kok();
  }
  KStatus write_sectors(uint32_t sector, uint32_t count, const void* in) override {
    CHECK(!failed_ && sector <= block_count() && count <= block_count() - sector);
    const size_t pos = sector * BLOCK_SIZE;
    if (pending_++ == 0) first_ = pos;
    memcpy(live_.data() + pos, in, count * BLOCK_SIZE);
    ++writes;
    return kok();
  }
  KStatus flush() override {
    CHECK(!failed_);
    failed_ = ++flushes == fail_;
    if (!failed_ || persist_ == Persist::All) {
      memcpy(durable_.data(), live_.data(), kSize);
    } else if (persist_ == Persist::FirstBlock) {
      CHECK(pending_ > 1 && first_ % kBlock == 0 && first_ <= kSize - kBlock);
      memcpy(durable_.data() + first_, live_.data() + first_, kBlock);
    }
    pending_ = 0;
    return failed_ ? kerr(KError::Io) : kok();
  }

  const Bytes& durable() const { return durable_; }
  void discard_cache() { live_ = durable_; }
  unsigned flushes = 0;
  unsigned writes = 0;

 private:
  Bytes durable_, live_;
  unsigned fail_;
  Persist persist_;
  bool failed_ = false;
  unsigned pending_ = 0;
  size_t first_ = 0;
};

uint64_t free_blocks(Ext4Fs& fs) {
  DaveOsStatFs stat{};
  CHECK(fs.statfs(&stat));
  return stat.bfree;
}

// A fresh mount must recover both the bytes and the allocation count. A
// second cold mount must not write anything (no replay or deferred cleanup).
void recover(const Bytes& image, const Bytes& expected, uint64_t free,
             bool dirty) {
  Disk disk(image);
  for (int pass = 0; pass < 2; ++pass) {
    const unsigned before = disk.writes;
    Ext4Fs fs;
    CHECK(fs.mount(disk));
    auto id = fs.lookup_at(fs.root_id(), "marker");
    CHECK(id && free_blocks(fs) == free);
    DaveWireStatus stat{};
    CHECK(fs.inode_status(*id, &stat) && stat.size == expected.size());
    Bytes data(expected.size());
    auto n = fs.read_kernel(*id, 0, data.data(), data.size());
    CHECK(n && *n == expected.size());
    CHECK(!memcmp(data.data(), expected.data(), expected.size()));
    fs.unmount();
    CHECK((disk.writes != before) == (dirty && pass == 0));
    disk.discard_cache();
  }
  CHECK(disk.flushes == (dirty ? 2u : 0u));
}

void fail_replay(const Bytes& committed, const Bytes& expected, uint64_t free) {
  for (unsigned barrier : {1u, 2u}) {
    for (auto mode : {Persist::None, Persist::FirstBlock, Persist::All}) {
      if (barrier == 2 && mode == Persist::FirstBlock) continue;
      Disk disk(committed, barrier, mode);
      Ext4Fs fs;
      auto st = fs.mount(disk);
      CHECK(!st && st.error() == KError::Io && !fs.mounted());
      CHECK(disk.flushes == barrier);
      recover(disk.durable(), expected, free,
              barrier != 2 || mode != Persist::All);
    }
  }
}

void run(const Bytes& image, unsigned barrier, Persist mode) {
  Disk disk(image, barrier, mode);
  Ext4Fs fs;
  CHECK(fs.mount(disk));
  auto id = fs.lookup_at(fs.root_id(), "marker");
  CHECK(id);
  const auto free = free_blocks(fs);
  const Bytes old{'o', 'l', 'd', '\n'};
  Bytes data(2 * kBlock + 37);
  for (size_t i = 0; i < data.size(); ++i) data[i] = (i + (i >> 8)) & 255;
  // Exercise JBD2 escaping and restoration in the same transaction as
  // overwrite, two new allocations and the inode size update.
  memcpy(data.data(), "\xc0\x3b\x39\x98", 4);
  auto write = [&] { return fs.write_kernel(*id, 0, data.data(), data.size()); };
  auto result = fs.transact(write);
  if (barrier) {
    CHECK(!result && result.error() == KError::Io && disk.flushes == barrier);
    auto sync = fs.sync();
    CHECK(!sync && sync.error() == KError::Io);
    auto retry = fs.transact(write);
    CHECK(!retry && retry.error() == KError::Io);
    DaveOsStatFs stat{};
    auto stats = fs.statfs(&stat);
    CHECK(!stats && stats.error() == KError::Io);
  } else {
    CHECK(result && *result == data.size() && disk.flushes == kClean);
  }
  fs.unmount();
  const unsigned persisted = barrier ? barrier - (mode != Persist::All) : kClean;
  const bool committed = persisted >= kCommit;
  recover(disk.durable(), committed ? data : old, committed ? free - 2 : free,
          persisted >= 2 && persisted < kClean);
  if (barrier == kCommit && mode == Persist::All) {
    fail_replay(disk.durable(), data, free - 2);
  }
}

}  // namespace

int main() {
  int fd = open("/barrier.img", O_RDONLY);
  CHECK(fd >= 0 && lseek(fd, 0, SEEK_END) == kSize);
  Bytes image(kSize);
  for (size_t pos = 0; pos < kSize;) {
    const auto n = pread(fd, image.data() + pos, kSize - pos, pos);
    CHECK(n > 0);
    pos += n;
  }
  close(fd);
  run(image, 0, Persist::All);
  // Invalidate stale records, dirty, descriptor/data, commit, home, clean.
  for (unsigned barrier = 1; barrier <= kClean; ++barrier) {
    printf("ext4: interrupting flush %u\n", barrier);
    run(image, barrier, Persist::None);
    run(image, barrier, Persist::All);
  }
  run(image, kCheckpoint, Persist::FirstBlock);
  puts("PASS-EXT4-BARRIERS");
  return 0;
}
