// QEMU-only test of ext4d's transaction and replay code. The fixture is
// read-only; only the simulated disk below sees writes or injected errors.
#include "fs/ext4.h"

#include <fcntl.h>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
constexpr size_t kBlock = EXT4_DEFAULT_BLOCK_SIZE;
constexpr size_t kSize = 4 * 1024 * 1024;
constexpr unsigned kDirty = 3;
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

enum class Persist { None, FirstBlock, All, Torn };

// A cut applies to every pending 4 KiB write. Offsets within the first
// sector split the JBD2 header, tag list, sequence or dirty marker.
struct Cut {
  size_t begin = 0;
  size_t end = kBlock;
  bool includes(size_t offset) const { return begin <= offset && offset < end; }
};

// Reads include pending writes. Only durable_ survives a simulated power
// cut. A failed flush may have persisted none, some, or all of its writes.
class Disk final : public BlockDevice {
 public:
  explicit Disk(std::span<const uint8_t> image, unsigned fail = 0,
                Persist persist = Persist::None, Cut cut = {})
      : fail_(fail), persist_(persist), cut_(cut) {
    CHECK(image.size() == kSize);
    memcpy(durable_.get(), image.data(), kSize);
    discard_cache();
  }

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
    memcpy(out, live_.get() + sector * BLOCK_SIZE, count * BLOCK_SIZE);
    return kok();
  }
  KStatus write_sectors(uint32_t sector, uint32_t count, const void* in) override {
    CHECK(!failed_ && sector <= block_count() && count <= block_count() - sector);
    const size_t pos = sector * BLOCK_SIZE;
    CHECK(pos % kBlock == 0 && count * BLOCK_SIZE == kBlock);
    pending_.push_back(pos);
    memcpy(live_.get() + pos, in, count * BLOCK_SIZE);
    ++writes;
    return kok();
  }
  KStatus flush() override {
    CHECK(!failed_);
    failed_ = ++flushes == fail_;
    const auto persist = failed_ ? persist_ : Persist::All;
    if (persist == Persist::FirstBlock) CHECK(pending_.size() > 1);
    if (persist != Persist::None) {
      const Cut range = persist == Persist::Torn ? cut_ : Cut{};
      CHECK(range.begin < range.end && range.end <= kBlock);
      for (size_t pos : pending_) {
        const auto off = pos + range.begin;
        memcpy(durable_.get() + off, live_.get() + off, range.end - range.begin);
        if (persist == Persist::FirstBlock) break;
      }
    }
    pending_.clear();
    return failed_ ? kerr(KError::Io) : kok();
  }

  std::span<const uint8_t> durable() const { return {durable_.get(), kSize}; }
  void discard_cache() {
    pending_.clear();
    memcpy(live_.get(), durable_.get(), kSize);
  }
  unsigned flushes = 0;
  unsigned writes = 0;

 private:
  std::unique_ptr<uint8_t[]> durable_{new uint8_t[kSize]};
  std::unique_ptr<uint8_t[]> live_{new uint8_t[kSize]};
  unsigned fail_;
  Persist persist_;
  bool failed_ = false;
  Cut cut_;
  std::vector<size_t> pending_;
};

uint64_t free_blocks(Ext4Fs& fs) {
  DaveOsStatFs stat{};
  CHECK(fs.statfs(&stat));
  return stat.bfree;
}

// A fresh mount must recover both the bytes and the allocation count. A
// second cold mount must not write anything (no replay or deferred cleanup).
void recover(std::span<const uint8_t> image, const Bytes& expected, uint64_t free,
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

void fail_replay(std::span<const uint8_t> committed, const Bytes& expected,
                 uint64_t free, Persist mode, Cut cut = {}) {
  for (unsigned barrier : {1u, 2u}) {
    if (barrier == 2 && mode == Persist::FirstBlock) continue;
    Disk disk(committed, barrier, mode, cut);
    Ext4Fs fs;
    auto st = fs.mount(disk);
    CHECK(!st && st.error() == KError::Io && !fs.mounted());
    CHECK(disk.flushes == barrier);
    const bool clean = barrier == 2 && (mode == Persist::All ||
        (mode == Persist::Torn && cut.includes(31)));
    recover(disk.durable(), expected, free, !clean);
  }
}

void run(const Bytes& image, unsigned barrier, Persist mode, Cut cut = {},
         std::span<const Cut> replay_cuts = {}) {
  Disk disk(image, barrier, mode, cut);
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
  // The fixture's sequence is 1, so the initially zero commit block needs
  // all twelve header bytes. Only byte 31 changes when setting s_start.
  const bool commit_written = mode == Persist::All ||
      (mode == Persist::Torn && cut.begin == 0 && cut.end >= 12);
  const bool marker_written = mode == Persist::All ||
      (mode == Persist::Torn && cut.includes(31));
  const bool committed = !barrier || barrier > kCommit ||
                         (barrier == kCommit && commit_written);
  const bool dirty = (barrier > kDirty || (barrier == kDirty && marker_written)) &&
                     (barrier < kClean || !marker_written);
  recover(disk.durable(), committed ? data : old, committed ? free - 2 : free, dirty);
  // Always start replay tests from a complete commit with no home writes.
  if (barrier == kCommit && mode == Persist::All) {
    if (replay_cuts.empty()) {
      for (auto persist : {Persist::None, Persist::FirstBlock, Persist::All}) {
        fail_replay(disk.durable(), data, free - 2, persist);
      }
    } else {
      for (auto range : replay_cuts) {
        fail_replay(disk.durable(), data, free - 2, Persist::Torn, range);
      }
    }
  }
}

// Replacing a directory across parents edits both directories, "..", link
// counts and allocation bitmaps. No partial combination may survive replay.
void interrupt_rename(const Bytes& image, unsigned barrier, Persist persist) {
  Disk disk(image, barrier, persist);
  Ext4Fs fs;
  CHECK(fs.mount(disk));
  auto left = fs.lookup_at(fs.root_id(), "left");
  auto right = fs.lookup_at(fs.root_id(), "right");
  CHECK(left && right);
  auto source = fs.lookup_at(*left, "source");
  auto victim = fs.lookup_at(*right, "victim");
  DaveOsStatFs before{};
  CHECK(source && victim && fs.statfs(&before));
  auto result = fs.transact([&] {
    return fs.rename_at(*left, "source", *right, "victim");
  });
  CHECK(!result && result.error() == KError::Io && disk.flushes == barrier);
  fs.unmount();
  const bool moved = barrier > kCommit || (barrier == kCommit && persist == Persist::All);
  Disk recovered(disk.durable());
  for (int i = 0; i < 2; ++i) {
    const auto writes = recovered.writes;
    Ext4Fs mounted;
    CHECK(mounted.mount(recovered));
    auto old = mounted.lookup_at(*left, "source");
    auto dst = mounted.lookup_at(*right, "victim");
    auto parent = mounted.lookup_at(*source, "..");
    if (moved) CHECK(!old && old.error() == KError::NotFound);
    else CHECK(old && *old == *source);
    CHECK(dst && *dst == (moved ? *source : *victim));
    CHECK(parent && *parent == (moved ? *right : *left));
    DaveWireStatus st{};
    CHECK(mounted.inode_status(*left, &st) && st.hard_link_count == (moved ? 2 : 3));
    CHECK(mounted.inode_status(*right, &st) && st.hard_link_count == 3);
    DaveOsStatFs after{};
    CHECK(mounted.statfs(&after));
    CHECK(after.bfree == before.bfree + moved && after.ffree == before.ffree + moved);
    mounted.unmount();
    if (i) CHECK(recovered.writes == writes);
    recovered.discard_cache();
  }
}

void torn(const Bytes& image) {
  std::vector<Cut> cuts;
  for (size_t end : {11u, 12u, 20u, 27u, 31u, 513u}) cuts.push_back({0, end});
  for (size_t end = BLOCK_SIZE; end < kBlock; end += BLOCK_SIZE) {
    cuts.push_back({0, end});
  }
  cuts.push_back({BLOCK_SIZE, kBlock});  // Persist all but the first sector.
  for (auto cut : cuts) {
    printf("ext4: persisting bytes [%zu,%zu)\n", cut.begin, cut.end);
    for (unsigned barrier = 1; barrier <= kClean; ++barrier) {
      run(image, barrier, Persist::Torn, cut);
    }
  }
  run(image, kCommit, Persist::All, {}, cuts);
}

}  // namespace

int main(int argc, char** argv) {
  int fd = open("/barrier.img", O_RDONLY);
  CHECK(fd >= 0 && lseek(fd, 0, SEEK_END) == kSize);
  Bytes image(kSize);
  for (size_t pos = 0; pos < kSize;) {
    const auto n = pread(fd, image.data() + pos, kSize - pos, pos);
    CHECK(n > 0);
    pos += n;
  }
  close(fd);
  if (argc == 2 && !strcmp(argv[1], "--torn")) {
    torn(image);
    puts("PASS-EXT4-TORN");
    return 0;
  }
  CHECK(argc == 1);
  run(image, 0, Persist::All);
  // Invalidate stale records, descriptor/data, dirty, commit, home, clean.
  for (unsigned barrier = 1; barrier <= kClean; ++barrier) {
    printf("ext4: interrupting flush %u\n", barrier);
    run(image, barrier, Persist::None);
    run(image, barrier, Persist::All);
    interrupt_rename(image, barrier, Persist::None);
    interrupt_rename(image, barrier, Persist::All);
  }
  run(image, kCheckpoint, Persist::FirstBlock);
  interrupt_rename(image, kCheckpoint, Persist::FirstBlock);
  puts("PASS-EXT4-BARRIERS");
  return 0;
}
