/*
 * Userspace SquashFS 4.0 filesystem service (Phase E2).
 *
 * Serves DAVEOS_SERVICE_CLASS_FS mounts requested via `mount -t svcfs <img|dev> <dir>`.
 * Supports uncompressed and zlib-compressed SquashFS 4.0 images. As with
 * a kernel SquashFS mount, the backing store must not change while mounted.
 */
#include "inflate.h"
#include "service.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;

constexpr uint32_t kSqMagic = 0x73717368u;
constexpr uint16_t kSqCompGzip = 1;
constexpr size_t kMetaBlockSize = 8192;
constexpr uint64_t kInvalidTable = 0xffffffffffffffffull;
constexpr uint32_t kNoFrag = 0xffffffffu;
// This reader keeps inode references and the fragment table in memory and
// materializes one directory at a time. Bound those costs even for bad images.
constexpr size_t kMaxInodes = 1u << 20;
constexpr size_t kMaxDirectoryBytes = 1u << 20;
constexpr size_t kMaxLinkBytes = 4095;

constexpr uint16_t kSqDir = 1;
constexpr uint16_t kSqReg = 2;
constexpr uint16_t kSqSym = 3;
constexpr uint16_t kSqBlk = 4;
constexpr uint16_t kSqChr = 5;
constexpr uint16_t kSqFifo = 6;
constexpr uint16_t kSqSock = 7;
constexpr uint16_t kSqLDir = 8;
constexpr uint16_t kSqLReg = 9;
constexpr uint16_t kSqLSym = 10;
constexpr uint16_t kSqLBlk = 11;
constexpr uint16_t kSqLChr = 12;
constexpr uint16_t kSqLFifo = 13;
constexpr uint16_t kSqLSock = 14;

/* VFS mode bits (match kernel/fs/vfs.h). */
constexpr uint32_t kVfsIfFifo = 0010000u;
constexpr uint32_t kVfsIfChr = 0020000u;
constexpr uint32_t kVfsIfDir = 0040000u;
constexpr uint32_t kVfsIfBlk = 0060000u;
constexpr uint32_t kVfsIfReg = 0100000u;
constexpr uint32_t kVfsIfLnk = 0120000u;
constexpr uint32_t kVfsIfSock = 0140000u;

struct Super {
  uint32_t magic;
  uint32_t inodes;
  uint32_t mkfs_time;
  uint32_t block_size;
  uint32_t fragments;
  uint16_t compression;
  uint16_t block_log;
  uint16_t flags;
  uint16_t no_ids;
  uint16_t major;
  uint16_t minor;
  uint64_t root_inode;
  uint64_t bytes_used;
  uint64_t id_table_start;
  uint64_t xattr_id_table_start;
  uint64_t inode_table_start;
  uint64_t directory_table_start;
  uint64_t fragment_table_start;
  uint64_t export_table_start;
};
static_assert(sizeof(Super) == 96);

struct FragEntry {
  uint64_t start;
  uint32_t size;
  uint32_t unused;
};
static_assert(sizeof(FragEntry) == 16);

struct Inode {
  uint16_t type = 0;
  uint16_t mode = 0;
  uint16_t uid_idx = 0;
  uint16_t gid_idx = 0;
  uint32_t mtime = 0;
  uint32_t ino = 0;
  uint32_t nlink = 1;
  uint32_t rdev = 0;
  uint64_t size = 0;
  /* Regular file */
  uint64_t blocks_start = 0;
  uint32_t frag_idx = kNoFrag;
  uint32_t frag_off = 0;
  std::vector<uint32_t> block_sizes;
  /* Directory */
  uint32_t dir_block = 0;
  uint16_t dir_off = 0;
  uint32_t dir_size = 0;
  uint32_t parent = 0;
  /* Symlink */
  std::string target;
};

struct DirEnt {
  uint32_t ino = 0;
  uint16_t type = 0;
  uint64_t ref = 0;
  std::string name;
};

uint16_t rd16(const uint8_t* p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
uint32_t rd32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
uint64_t rd64(const uint8_t* p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

bool decompress_zlib(const uint8_t* src, size_t src_len, size_t limit,
                     std::vector<uint8_t>* out) {
  if (src_len < 6) {
    return false;
  }
  const uint8_t cmf = src[0];
  const uint8_t flg = src[1];
  if ((cmf & 0x0fu) != 8u || (((uint16_t{cmf} << 8) | flg) % 31u) != 0u) {
    return false;
  }
  if ((flg & 0x20u) != 0 || (cmf >> 4) > 7) {
    return false;
  }
  auto r = inflate::raw(src + 2, src_len - 6, limit);
  if (!r.ok) {
    return false;
  }
  uint32_t a = 1, b = 0;
  for (uint8_t byte : r.data) {
    a = (a + byte) % 65521;
    b = (b + a) % 65521;
  }
  const uint8_t* sum = src + src_len - 4;
  if (b != (uint32_t{sum[0]} << 8 | sum[1]) ||
      a != (uint32_t{sum[2]} << 8 | sum[3])) {
    return false;
  }
  *out = std::move(r.data);
  return true;
}

uint32_t vfs_mode_of(const Inode& in) {
  const uint32_t perm = in.mode & 07777u;
  switch (in.type) {
    case kSqDir:
    case kSqLDir:
      return kVfsIfDir | perm;
    case kSqReg:
    case kSqLReg:
      return kVfsIfReg | perm;
    case kSqSym:
    case kSqLSym:
      return kVfsIfLnk | perm;
    case kSqChr:
    case kSqLChr:
      return kVfsIfChr | perm;
    case kSqBlk:
    case kSqLBlk:
      return kVfsIfBlk | perm;
    case kSqFifo:
    case kSqLFifo:
      return kVfsIfFifo | perm;
    case kSqSock:
    case kSqLSock:
      return kVfsIfSock | perm;
    default:
      return perm;
  }
}

uint32_t dirent_type_of(uint16_t sq_type) {
  switch (sq_type) {
    case kSqDir:
    case kSqLDir:
      return DT_DIR;
    case kSqReg:
    case kSqLReg:
      return DT_REG;
    case kSqSym:
    case kSqLSym:
      return DT_LNK;
    case kSqChr:
    case kSqLChr:
      return DT_CHR;
    case kSqBlk:
    case kSqLBlk:
      return DT_BLK;
    case kSqFifo:
    case kSqLFifo:
      return DT_FIFO;
    default:
      return DT_UNKNOWN;
  }
}

class SquashMount {
 public:
  ~SquashMount() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }

  int mount(Endpoint& ep, uint64_t request_id) {
    fd_ = daveos::service::fd_result(syscall(
        SYS_ioctl, ep.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_MOUNT_FD),
        &request_id));
    if (fd_ < 0) {
      return -errno;
    }
    const off_t bytes = lseek(fd_, 0, SEEK_END);
    if (bytes < 0) {
      return -errno;
    }
    limit_ = static_cast<uint64_t>(bytes);
    if (!read_at(0, &sb_, sizeof(sb_))) {
      return -EIO;
    }
    if (sb_.magic != kSqMagic || sb_.major != 4 || sb_.minor != 0) {
      return -EINVAL;
    }
    if (sb_.compression != kSqCompGzip) {
      return -EOPNOTSUPP;
    }
    if (sb_.block_log < 12 || sb_.block_log > 20 ||
        sb_.block_size != (1u << sb_.block_log) ||
        sb_.bytes_used < sizeof(sb_) || sb_.bytes_used > limit_ ||
        sb_.inode_table_start >= sb_.bytes_used ||
        sb_.directory_table_start > sb_.bytes_used ||
        sb_.inodes == 0 || sb_.inodes > kMaxInodes ||
        sb_.fragments > sb_.inodes || sb_.no_ids == 0) {
      return -EINVAL;
    }
    limit_ = sb_.bytes_used;
    if (!load_ids() || !load_fragments()) {
      return -EIO;
    }
    Inode root{};
    if (!parse_inode(sb_.root_inode, &root) ||
        (root.type != kSqDir && root.type != kSqLDir)) {
      return -EIO;
    }
    root_ino_ = root.ino;
    refs_[root.ino] = sb_.root_inode;
    return 0;
  }

  uint32_t root_id() const { return root_ino_; }
  const Super& super() const { return sb_; }

  bool get_inode(uint32_t ino, Inode* out) {
    auto it = refs_.find(ino);
    if (it == refs_.end()) {
      return false;
    }
    return parse_inode(it->second, out) && out->ino == ino;
  }

  uint32_t uid_of(uint16_t idx) const {
    return idx < ids_.size() ? ids_[idx] : 0;
  }

  // One directory per mount makes sequential readdir linear. Requests are
  // serialized and all uses of the returned entries end before the next RPC.
  const std::vector<DirEnt>* list_dir(uint32_t dir_ino) {
    if (dir_ino == 0) return nullptr;
    if (dir_ino != cached_dir_) {
      cached_dir_ = 0;
      if (!decode_dir(dir_ino, &entries_)) return nullptr;
      cached_dir_ = dir_ino;
    }
    return &entries_;
  }

 private:
  bool decode_dir(uint32_t dir_ino, std::vector<DirEnt>* out) {
    Inode dir{};
    if (!get_inode(dir_ino, &dir)) {
      return false;
    }
    if (dir.type != kSqDir && dir.type != kSqLDir) {
      return false;
    }
    if (dir.dir_size < 3 || dir.dir_size - 3 > kMaxDirectoryBytes) {
      return false;
    }
    const size_t total = dir.dir_size - 3;
    std::vector<uint8_t> raw(total);
    if (total > 0 &&
        !read_meta(sb_.directory_table_start, dir.dir_block, dir.dir_off,
                   raw.data(), total)) {
      return false;
    }
    out->clear();
    size_t pos = 0;
    while (pos + 12 <= total) {
      const uint32_t count = rd32(raw.data() + pos) + 1;
      if (count == 0 || count > 256) {
        return false;
      }
      const uint32_t start_block = rd32(raw.data() + pos + 4);
      const uint32_t base_ino = rd32(raw.data() + pos + 8);
      pos += 12;
      for (uint32_t i = 0; i < count; ++i) {
        if (pos + 8 > total) {
          return false;
        }
        const uint16_t off = rd16(raw.data() + pos);
        const int16_t ino_diff = static_cast<int16_t>(rd16(raw.data() + pos + 2));
        const uint16_t type = rd16(raw.data() + pos + 4);
        const size_t name_len = rd16(raw.data() + pos + 6) + 1;
        pos += 8;
        if (name_len > 255 || name_len > total - pos ||
            memchr(raw.data() + pos, '/', name_len) ||
            memchr(raw.data() + pos, 0, name_len)) {
          return false;
        }
        DirEnt e{};
        const int64_t ino = static_cast<int64_t>(base_ino) + ino_diff;
        if (ino < 1 || ino > sb_.inodes || off >= kMetaBlockSize) {
          return false;
        }
        e.ino = static_cast<uint32_t>(ino);
        e.type = type;
        e.ref = (uint64_t{start_block} << 16) | off;
        e.name.assign(reinterpret_cast<const char*>(raw.data() + pos), name_len);
        if (e.name == "." || e.name == "..") {
          return false;
        }
        auto known = refs_.find(e.ino);
        if (known != refs_.end() && known->second != e.ref) {
          return false;
        }
        refs_[e.ino] = e.ref;
        out->push_back(std::move(e));
        pos += name_len;
      }
    }
    return pos == total;
  }

 public:
  int read_file(uint32_t ino, uint64_t offset, uint8_t* dst, size_t len) {
    Inode in{};
    if (!get_inode(ino, &in)) {
      return -ENOENT;
    }
    if (in.type != kSqReg && in.type != kSqLReg) {
      return -EINVAL;
    }
    if (offset >= in.size || len == 0) {
      return 0;
    }
    const size_t want =
        static_cast<size_t>(std::min<uint64_t>(len, in.size - offset));
    size_t done = 0;
    while (done < want) {
      const uint64_t cur = offset + done;
      const uint32_t blk_idx = static_cast<uint32_t>(cur / sb_.block_size);
      const size_t blk_off = static_cast<size_t>(cur % sb_.block_size);
      const size_t take = std::min(want - done, sb_.block_size - blk_off);

      size_t start = blk_off;
      if (blk_idx < in.block_sizes.size()) {
        uint64_t disk_off = in.blocks_start;
        for (uint32_t i = 0; i < blk_idx; ++i) {
          if (disk_off > limit_) {
            return -EIO;
          }
          disk_off += in.block_sizes[i] & 0x00ffffffu;
        }
        const uint32_t packed = in.block_sizes[blk_idx];
        if (!load_block(disk_off, packed)) {
          return -EIO;
        }
      } else if (in.frag_idx != kNoFrag && in.frag_idx < frags_.size()) {
        const FragEntry& fe = frags_[in.frag_idx];
        if (!load_block(fe.start, fe.size)) {
          return -EIO;
        }
        start += in.frag_off;
      } else {
        return -EIO;
      }
      if (start + take > block_.size()) {
        return -EIO;
      }
      memcpy(dst + done, block_.data() + start, take);
      done += take;
    }
    return static_cast<int>(done);
  }

 private:
  bool read_at(uint64_t off, void* dst, size_t n) const {
    // BlockOpenDevice supports seek/read, not pread. This descriptor is
    // private to one mount and requests are serviced serially.
    if (off > limit_ || n > limit_ - off ||
        lseek(fd_, static_cast<off_t>(off), SEEK_SET) < 0) {
      return false;
    }
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < n) {
      ssize_t r = read(fd_, p + done, n - done);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r <= 0) {
        return false;
      }
      done += static_cast<size_t>(r);
    }
    return true;
  }

  bool read_meta_block(uint64_t disk_off, std::vector<uint8_t>* out,
                       uint64_t* next_off) const {
    uint16_t hdr = 0;
    if (!read_at(disk_off, &hdr, sizeof(hdr))) {
      return false;
    }
    const bool uncompressed = (hdr & 0x8000u) != 0;
    const size_t raw_len = hdr & 0x7fffu;
    if (raw_len == 0 || raw_len > kMetaBlockSize) {
      return false;
    }
    std::vector<uint8_t> raw(raw_len);
    if (!read_at(disk_off + 2, raw.data(), raw_len)) {
      return false;
    }
    if (next_off != nullptr) {
      *next_off = disk_off + 2 + raw_len;
    }
    if (uncompressed) {
      *out = std::move(raw);
      return true;
    }
    return decompress_zlib(raw.data(), raw.size(), kMetaBlockSize, out);
  }

  bool read_meta(uint64_t table_start, uint32_t block, uint16_t off, void* dst,
                 size_t len) const {
    auto* p = static_cast<uint8_t*>(dst);
    uint64_t disk_off = table_start + block;
    size_t cur_off = off;
    size_t done = 0;
    while (done < len) {
      std::vector<uint8_t> blk;
      uint64_t next = 0;
      if (!read_meta_block(disk_off, &blk, &next)) {
        return false;
      }
      if (cur_off >= blk.size()) {
        return false;
      }
      const size_t take = std::min(len - done, blk.size() - cur_off);
      memcpy(p + done, blk.data() + cur_off, take);
      done += take;
      disk_off = next;
      cur_off = 0;
    }
    return true;
  }

  // A single compressed block can span several service payloads.
  bool load_block(uint64_t disk_off, uint32_t packed) {
    if (!block_.empty() && disk_off == block_off_ && packed == block_size_) {
      return true;
    }
    std::vector<uint8_t> next;
    if (!read_data_block(disk_off, packed, &next)) return false;
    block_ = std::move(next);
    block_off_ = disk_off;
    block_size_ = packed;
    return true;
  }

  bool read_data_block(uint64_t disk_off, uint32_t packed,
                       std::vector<uint8_t>* out) const {
    const size_t raw_len = packed & 0x00ffffffu;
    const bool uncompressed = (packed & (1u << 24)) != 0;
    if (raw_len > sb_.block_size || (packed >> 25) != 0) {
      return false;
    }
    if (raw_len == 0) {
      out->assign(sb_.block_size, 0);
      return true;
    }
    std::vector<uint8_t> raw(raw_len);
    if (!read_at(disk_off, raw.data(), raw_len)) {
      return false;
    }
    if (uncompressed) {
      *out = std::move(raw);
      return true;
    }
    return decompress_zlib(raw.data(), raw.size(), sb_.block_size, out);
  }

  bool load_ids() {
    if (sb_.id_table_start == kInvalidTable) {
      return false;
    }
    const size_t ptrs = (size_t{sb_.no_ids} * 4 + kMetaBlockSize - 1) / kMetaBlockSize;
    std::vector<uint64_t> tbl(ptrs);
    if (!read_at(sb_.id_table_start, tbl.data(), ptrs * sizeof(uint64_t))) {
      return false;
    }
    ids_.reserve(sb_.no_ids);
    for (uint64_t off : tbl) {
      std::vector<uint8_t> blk;
      if (!read_meta_block(off, &blk, nullptr)) {
        return false;
      }
      for (size_t i = 0; i + 4 <= blk.size() && ids_.size() < sb_.no_ids; i += 4) {
        ids_.push_back(rd32(blk.data() + i));
      }
    }
    return ids_.size() == sb_.no_ids;
  }

  bool load_fragments() {
    if (sb_.fragments == 0) {
      return true;
    }
    const size_t ptrs =
        (size_t{sb_.fragments} * sizeof(FragEntry) + kMetaBlockSize - 1) /
        kMetaBlockSize;
    std::vector<uint64_t> tbl(ptrs);
    if (!read_at(sb_.fragment_table_start, tbl.data(), ptrs * sizeof(uint64_t))) {
      return false;
    }
    frags_.reserve(sb_.fragments);
    for (uint64_t off : tbl) {
      std::vector<uint8_t> blk;
      if (!read_meta_block(off, &blk, nullptr)) {
        return false;
      }
      for (size_t i = 0;
           i + sizeof(FragEntry) <= blk.size() && frags_.size() < sb_.fragments;
           i += sizeof(FragEntry)) {
        FragEntry fe{};
        memcpy(&fe, blk.data() + i, sizeof(fe));
        frags_.push_back(fe);
      }
    }
    return frags_.size() == sb_.fragments;
  }

  bool parse_inode(uint64_t ref, Inode* out) const {
    if (ref >> 48) {
      return false;
    }
    const uint32_t blk = static_cast<uint32_t>(ref >> 16);
    const uint16_t off = static_cast<uint16_t>(ref & 0xffffu);
    uint8_t hdr[16];
    if (!read_meta(sb_.inode_table_start, blk, off, hdr, sizeof(hdr))) {
      return false;
    }
    *out = Inode{};
    out->type = rd16(hdr + 0);
    out->mode = rd16(hdr + 2);
    out->uid_idx = rd16(hdr + 4);
    out->gid_idx = rd16(hdr + 6);
    out->mtime = rd32(hdr + 8);
    out->ino = rd32(hdr + 12);
    if (!out->ino || out->ino > sb_.inodes || out->uid_idx >= ids_.size() ||
        out->gid_idx >= ids_.size() || out->type < kSqDir || out->type > kSqLSock) {
      return false;
    }

    if (out->type == kSqDir) {
      uint8_t b[32];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->dir_block = rd32(b + 16);
      out->nlink = rd32(b + 20);
      out->dir_size = rd16(b + 24);
      out->size = out->dir_size;
      out->dir_off = rd16(b + 26);
      out->parent = rd32(b + 28);
      return true;
    }
    if (out->type == kSqLDir) {
      uint8_t b[40];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->nlink = rd32(b + 16);
      out->dir_size = rd32(b + 20);
      out->size = out->dir_size;
      out->dir_block = rd32(b + 24);
      out->dir_off = rd16(b + 34);
      out->parent = rd32(b + 28);
      return true;
    }
    if (out->type == kSqReg) {
      uint8_t b[32];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->blocks_start = rd32(b + 16);
      out->frag_idx = rd32(b + 20);
      out->frag_off = rd32(b + 24);
      out->size = rd32(b + 28);
      const size_t nblks = out->frag_idx == kNoFrag
                               ? static_cast<size_t>((out->size + sb_.block_size - 1) /
                                                     sb_.block_size)
                               : static_cast<size_t>(out->size / sb_.block_size);
      if (nblks > 0) {
        std::vector<uint8_t> full(32 + nblks * 4);
        if (!read_meta(sb_.inode_table_start, blk, off, full.data(), full.size())) {
          return false;
        }
        out->block_sizes.resize(nblks);
        for (size_t i = 0; i < nblks; ++i) {
          out->block_sizes[i] = rd32(full.data() + 32 + i * 4);
        }
      }
      return true;
    }
    if (out->type == kSqLReg) {
      uint8_t b[56];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->blocks_start = rd64(b + 16);
      out->size = rd64(b + 24);
      // FsStatResult.size is 32-bit. Together with the 4 KiB minimum
      // block size this also bounds the block index to at most 4 MiB.
      if (out->size > UINT32_MAX) {
        return false;
      }
      out->nlink = rd32(b + 40);
      out->frag_idx = rd32(b + 44);
      out->frag_off = rd32(b + 48);
      const size_t nblks = out->frag_idx == kNoFrag
                               ? static_cast<size_t>((out->size + sb_.block_size - 1) /
                                                     sb_.block_size)
                               : static_cast<size_t>(out->size / sb_.block_size);
      if (nblks > 0) {
        std::vector<uint8_t> full(56 + nblks * 4);
        if (!read_meta(sb_.inode_table_start, blk, off, full.data(), full.size())) {
          return false;
        }
        out->block_sizes.resize(nblks);
        for (size_t i = 0; i < nblks; ++i) {
          out->block_sizes[i] = rd32(full.data() + 56 + i * 4);
        }
      }
      return true;
    }
    if (out->type == kSqSym || out->type == kSqLSym) {
      uint8_t b[24];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->nlink = rd32(b + 16);
      const uint32_t tlen = rd32(b + 20);
      if (tlen == 0 || tlen > kMaxLinkBytes) {
        return false;
      }
      out->size = tlen;
      std::vector<uint8_t> full(24 + tlen);
      if (!read_meta(sb_.inode_table_start, blk, off, full.data(), full.size())) {
        return false;
      }
      out->target.assign(reinterpret_cast<const char*>(full.data() + 24), tlen);
      return out->target.find('\0') == std::string::npos;
    }
    if (out->type == kSqChr || out->type == kSqBlk || out->type == kSqLChr ||
        out->type == kSqLBlk) {
      uint8_t b[24];
      if (!read_meta(sb_.inode_table_start, blk, off, b, sizeof(b))) {
        return false;
      }
      out->nlink = rd32(b + 16);
      out->rdev = rd32(b + 20);
      return true;
    }
    return true;
  }

  int fd_ = -1;
  uint64_t limit_ = 0;
  Super sb_{};
  uint32_t root_ino_ = 0;
  std::vector<uint32_t> ids_;
  std::vector<FragEntry> frags_;
  std::unordered_map<uint32_t, uint64_t> refs_;
  uint32_t cached_dir_ = 0;
  std::vector<DirEnt> entries_;
  uint64_t block_off_ = 0;
  uint32_t block_size_ = 0;
  std::vector<uint8_t> block_;
};

class SquashService {
 public:
  void handle(Endpoint& ep, const Request& req) {
    const uint64_t oid = req.object_id();
    switch (req.body_case()) {
      case Request::kReleaseFieldNumber:
        mounts_.erase(oid);
        return;
      case Request::kCancelFieldNumber:
        return;
      case Request::kFsMountFieldNumber:
        on_mount(ep, req, oid);
        return;
      case Request::kFsLookupFieldNumber:
        on_lookup(ep, req, oid);
        return;
      case Request::kFsStatFieldNumber:
        on_stat(ep, req, oid);
        return;
      case Request::kFsStatfsFieldNumber:
        on_statfs(ep, req, oid);
        return;
      case Request::kFsReadFieldNumber:
        on_read(ep, req, oid);
        return;
      case Request::kFsReaddirFieldNumber:
        on_readdir(ep, req, oid);
        return;
      case Request::kFsReadlinkFieldNumber:
        on_readlink(ep, req, oid);
        return;
      case Request::kFsChildNameFieldNumber:
        on_child_name(ep, req, oid);
        return;
      default:
        ep.reply(req, -ENOSYS);
        return;
    }
  }

 private:
  SquashMount* find(uint64_t oid) {
    auto it = mounts_.find(oid);
    return it == mounts_.end() ? nullptr : it->second.get();
  }

  void on_mount(Endpoint& ep, const Request& req, uint64_t oid) {
    auto m = std::make_unique<SquashMount>();
    int err = m->mount(ep, req.request_id());
    if (err < 0) {
      m.reset();  // close the claimed descriptor before waking the caller
      ep.reply(req, err);
      return;
    }
    const uint32_t root = m->root_id();
    mounts_[oid] = std::move(m);
    ep.reply(req, 0, [root](Reply& msg) {
      msg.mutable_fs_mounted()->set_root_id(root);
    });
  }

  void on_lookup(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const uint32_t dir = req.fs_lookup().dir();
    const std::string_view name = req.fs_lookup().name();
    if (name == ".." || name == ".") {
      Inode node{};
      if (!m->get_inode(dir, &node) ||
          (node.type != kSqDir && node.type != kSqLDir)) {
        ep.reply(req, -ENOTDIR);
        return;
      }
      const uint32_t id = name == "." || dir == m->root_id() ? dir : node.parent;
      ep.reply(req, 0, [id](Reply& msg) { msg.mutable_fs_node()->set_id(id); });
      return;
    }
    const auto* entries = m->list_dir(dir);
    if (!entries) {
      ep.reply(req, -EIO);
      return;
    }
    for (const auto& e : *entries) {
      if (e.name == name) {
        const uint32_t id = e.ino;
        ep.reply(req, 0, [id](Reply& msg) { msg.mutable_fs_node()->set_id(id); });
        return;
      }
    }
    ep.reply(req, -ENOENT);
  }

  void on_stat(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    Inode in{};
    if (!m->get_inode(req.fs_stat().id(), &in)) {
      ep.reply(req, -ENOENT);
      return;
    }
    const uint32_t mode = vfs_mode_of(in);
    const uint32_t uid = m->uid_of(in.uid_idx);
    const uint32_t gid = m->uid_of(in.gid_idx);
    const int64_t mtime_ns = int64_t{in.mtime} * 1000000000ll;
    ep.reply(req, 0, [&](Reply& msg) {
      auto* r = msg.mutable_fs_stat_result();
      r->set_mode(mode);
      r->set_size(static_cast<uint32_t>(in.size));
      r->set_nlink(in.nlink);
      r->set_uid(uid);
      r->set_gid(gid);
      r->set_rdev(in.rdev);
      r->set_atime_ns(mtime_ns);
      r->set_mtime_ns(mtime_ns);
      r->set_ctime_ns(mtime_ns);
      r->set_ino(in.ino);
    });
  }

  void on_statfs(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const Super& sb = m->super();
    ep.reply(req, 0, [&](Reply& msg) {
      auto* r = msg.mutable_fs_statfs_result();
      r->set_bsize(sb.block_size);
      r->set_blocks((sb.bytes_used + sb.block_size - 1) / sb.block_size);
      r->set_bfree(0);
      r->set_bavail(0);
      r->set_files(sb.inodes);
      r->set_ffree(0);
      r->set_fstype("squashfs");
    });
  }

  void on_read(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const auto& r = req.fs_read();
    const size_t want = std::min<size_t>(r.size(), ep.payload_max());
    std::vector<uint8_t> buf(want);
    int n = m->read_file(r.id(), r.offset(), buf.data(), want);
    if (n < 0) {
      ep.reply(req, n);
      return;
    }
    ep.reply_data(req, static_cast<size_t>(n),
                  [&](uint8_t* dst) { memcpy(dst, buf.data(), static_cast<size_t>(n)); });
  }

  void on_readdir(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const auto* entries = m->list_dir(req.fs_readdir().dir());
    if (!entries) {
      ep.reply(req, -EIO);
      return;
    }
    const size_t idx = static_cast<size_t>(req.fs_readdir().offset());
    if (idx >= entries->size()) {
      ep.reply(req, 0, [](Reply& msg) {
        msg.mutable_fs_dir_entry()->set_valid(false);
      });
      return;
    }
    const DirEnt& e = (*entries)[idx];
    ep.reply(req, 0, [&](Reply& msg) {
      auto* r = msg.mutable_fs_dir_entry();
      r->set_ino(e.ino);
      r->set_type(dirent_type_of(e.type));
      r->set_next_offset(idx + 1);
      r->set_name(e.name);
      r->set_valid(true);
    });
  }

  void on_readlink(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    Inode in{};
    if (!m->get_inode(req.fs_readlink().id(), &in)) {
      ep.reply(req, -ENOENT);
      return;
    }
    if (in.type != kSqSym && in.type != kSqLSym) {
      ep.reply(req, -EINVAL);
      return;
    }
    ep.reply_data(req, in.target.size(), [&](uint8_t* dst) {
      memcpy(dst, in.target.data(), in.target.size());
    });
  }

  void on_child_name(Endpoint& ep, const Request& req, uint64_t oid) {
    SquashMount* m = find(oid);
    if (m == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const auto* entries = m->list_dir(req.fs_child_name().dir());
    if (!entries) {
      ep.reply(req, -EIO);
      return;
    }
    const uint32_t child = req.fs_child_name().child();
    for (const auto& e : *entries) {
      if (e.ino == child) {
        ep.reply(req, 0, [&](Reply& msg) {
          msg.mutable_fs_string()->set_value(e.name);
        });
        return;
      }
    }
    ep.reply(req, -ENOENT);
  }

  std::unordered_map<uint64_t, std::unique_ptr<SquashMount>> mounts_;
};

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) {
    fprintf(stderr, "squashfsd: attach failed\n");
    return 1;
  }
  SquashService svc;
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    svc.handle(ep, *req);
  }
  return 0;
}
