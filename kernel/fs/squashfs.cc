#include "squashfs.h"

#include "pmm.h"
#include "thread.h"
#include "uaccess.h"
#include "zlib_inflate.h"

#include <stdio.h>
#include <string.h>

namespace {

class FsLockScope {
 public:
  explicit FsLockScope(Mutex& m)
      : m_(scheduler.current != nullptr ? &m : nullptr) {
    if (m_ != nullptr) {
      m_->lock();
    }
  }
  ~FsLockScope() {
    if (m_ != nullptr) {
      m_->unlock_if_owned();
    }
  }
  FsLockScope(const FsLockScope&) = delete;
  FsLockScope& operator=(const FsLockScope&) = delete;

 private:
  Mutex* m_;
};

uint16_t le16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t le64(const uint8_t* p) {
  return static_cast<uint64_t>(le32(p)) |
         (static_cast<uint64_t>(le32(p + 4)) << 32);
}

constexpr uint16_t kInodeDir = 1;
constexpr uint16_t kInodeFile = 2;
constexpr uint16_t kInodeSymlink = 3;
constexpr uint16_t kInodeBlk = 4;
constexpr uint16_t kInodeChr = 5;
constexpr uint16_t kInodeFifo = 6;
constexpr uint16_t kInodeSock = 7;
constexpr uint16_t kInodeExtDir = 8;
constexpr uint16_t kInodeExtFile = 9;
constexpr uint16_t kInodeExtSymlink = 10;
constexpr uint16_t kInodeExtBlk = 11;
constexpr uint16_t kInodeExtChr = 12;
constexpr uint16_t kInodeExtFifo = 13;
constexpr uint16_t kInodeExtSock = 14;

constexpr uint16_t kFlagUncompressedInodes = 0x0001;
constexpr uint16_t kFlagUncompressedData = 0x0002;
constexpr uint16_t kFlagUncompressedFragments = 0x0008;
constexpr uint16_t kFlagNoFragments = 0x0010;
constexpr uint16_t kFlagUncompressedIds = 0x0800;

constexpr size_t kRefSlots = 2048;

}  // namespace

SquashFs squashfs{};

bool SquashFs::probe_super(BlockDevice& dev) {
  if (dev.block_count() < 1) {
    return false;
  }
  uint8_t buf[BLOCK_SIZE];
  if (!dev.read_sectors(0, 1, buf)) {
    return false;
  }
  return le32(buf) == SQUASHFS_MAGIC && le16(buf + 28) == SQUASHFS_MAJOR;
}

KStatus SquashFs::read_at(uint64_t off, void* dst, size_t n) const {
  if (dev_ == nullptr || dst == nullptr || bounce_ == nullptr) {
    return kerr(KError::Inval);
  }
  auto* out = static_cast<uint8_t*>(dst);
  uint64_t disk_bytes =
      static_cast<uint64_t>(dev_->block_count()) * BLOCK_SIZE;
  if (off > disk_bytes || n > disk_bytes - off) {
    return kerr(KError::Inval);
  }
  while (n > 0) {
    uint32_t sector = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    size_t chunk = PAGE_SIZE - boff;
    if (chunk > n) {
      chunk = n;
    }
    uint32_t nsec =
        static_cast<uint32_t>((boff + chunk + BLOCK_SIZE - 1) / BLOCK_SIZE);
    if (auto st = dev_->read_sectors(sector, nsec, bounce_); !st) {
      return st;
    }
    memcpy(out, bounce_ + boff, chunk);
    out += chunk;
    off += chunk;
    n -= chunk;
  }
  return kok();
}

KStatus SquashFs::decompress(const uint8_t* src, size_t src_len, uint8_t* dst,
                             size_t dst_cap, size_t* out_len,
                             bool uncompressed) const {
  if (src == nullptr || dst == nullptr || out_len == nullptr) {
    return kerr(KError::Inval);
  }
  if (uncompressed) {
    if (src_len > dst_cap) {
      return kerr(KError::Inval);
    }
    memcpy(dst, src, src_len);
    *out_len = src_len;
    return kok();
  }
  if (sb_.compression != SQUASHFS_COMP_GZIP) {
    return kerr(KError::Notsup);
  }
  if (!zlib_inflate::zlib(src, src_len, dst, dst_cap, out_len)) {
    return kerr(KError::Inval);
  }
  return kok();
}

KStatus SquashFs::read_meta_block(uint64_t disk_off, uint8_t* out,
                                  size_t* out_len, uint64_t* next_off) const {
  if (out == nullptr || out_len == nullptr || next_off == nullptr) {
    return kerr(KError::Inval);
  }
  if (meta_cache_valid_ && meta_cache_off_ == disk_off && meta_ != nullptr) {
    if (out != meta_) {
      memcpy(out, meta_, meta_cache_len_);
    }
    *out_len = meta_cache_len_;
    *next_off = meta_cache_next_;
    return kok();
  }
  uint8_t hdr[2];
  if (auto st = read_at(disk_off, hdr, 2); !st) {
    return st;
  }
  uint16_t packed = le16(hdr);
  bool uncompressed = (packed & 0x8000u) != 0;
  uint16_t sz = packed & 0x7fffu;
  if (sz == 0 || sz > SQUASHFS_METADATA_SIZE) {
    return kerr(KError::Inval);
  }
  if (auto st = read_at(disk_off + 2, packed_, sz); !st) {
    return st;
  }
  size_t got = 0;
  uint8_t* dest = meta_ != nullptr ? meta_ : out;
  if (auto st = decompress(packed_, sz, dest, SQUASHFS_METADATA_SIZE, &got,
                           uncompressed);
      !st) {
    return st;
  }
  if (out != dest) {
    memcpy(out, dest, got);
  }
  meta_cache_valid_ = dest == meta_;
  meta_cache_off_ = disk_off;
  meta_cache_next_ = disk_off + 2 + sz;
  meta_cache_len_ = got;
  *out_len = got;
  *next_off = meta_cache_next_;
  return kok();
}

KStatus SquashFs::read_meta(uint64_t table_start, uint32_t block,
                            uint16_t offset, void* dst, size_t n) const {
  if (dst == nullptr || meta_ == nullptr) {
    return kerr(KError::Inval);
  }
  auto* out = static_cast<uint8_t*>(dst);
  uint64_t disk = table_start + block;
  uint16_t skip = offset;
  while (n > 0) {
    size_t got = 0;
    uint64_t next = 0;
    if (auto st = read_meta_block(disk, meta_, &got, &next); !st) {
      return st;
    }
    if (skip > got) {
      return kerr(KError::Inval);
    }
    size_t chunk = got - skip;
    if (chunk > n) {
      chunk = n;
    }
    memcpy(out, meta_ + skip, chunk);
    out += chunk;
    n -= chunk;
    skip = 0;
    disk = next;
  }
  return kok();
}

KStatus SquashFs::load_ids() {
  if (sb_.no_ids == 0) {
    return kok();
  }
  auto pages = pmm.alloc_contiguous(
      (static_cast<size_t>(sb_.no_ids) * 4 + PAGE_SIZE - 1) / PAGE_SIZE);
  if (!pages) {
    return kerr(KError::Nomem);
  }
  ids_ = static_cast<uint32_t*>(*pages);
  size_t index_bytes = ((static_cast<size_t>(sb_.no_ids) * 4 +
                         SQUASHFS_METADATA_SIZE - 1) /
                        SQUASHFS_METADATA_SIZE) *
                       8;
  auto* index = packed_;
  if (index_bytes > PAGE_SIZE) {
    return kerr(KError::Inval);
  }
  if (auto st = read_at(sb_.id_table_start, index, index_bytes); !st) {
    return st;
  }
  size_t done = 0;
  size_t nindex = index_bytes / 8;
  bool uncompressed = (sb_.flags & kFlagUncompressedIds) != 0;
  for (size_t i = 0; i < nindex && done < sb_.no_ids; i++) {
    uint64_t loc = le64(index + i * 8);
    size_t got = 0;
    uint64_t next = 0;
    if (uncompressed) {
      /* Still stored as a metadata block. */
    }
    if (auto st = read_meta_block(loc, meta_, &got, &next); !st) {
      return st;
    }
    size_t n = got / 4;
    if (done + n > sb_.no_ids) {
      n = sb_.no_ids - done;
    }
    for (size_t j = 0; j < n; j++) {
      ids_[done + j] = le32(meta_ + j * 4);
    }
    done += n;
  }
  return done == sb_.no_ids ? kok() : kerr(KError::Inval);
}

KStatus SquashFs::load_fragments() {
  if (sb_.fragments == 0 || (sb_.flags & kFlagNoFragments) != 0) {
    return kok();
  }
  size_t bytes = static_cast<size_t>(sb_.fragments) * sizeof(Frag);
  auto pages =
      pmm.alloc_contiguous((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
  if (!pages) {
    return kerr(KError::Nomem);
  }
  frags_ = static_cast<Frag*>(*pages);
  size_t nindex =
      (static_cast<size_t>(sb_.fragments) * 16 + SQUASHFS_METADATA_SIZE - 1) /
      SQUASHFS_METADATA_SIZE;
  if (nindex * 8 > PAGE_SIZE) {
    return kerr(KError::Inval);
  }
  if (auto st = read_at(sb_.fragment_table_start, packed_, nindex * 8); !st) {
    return st;
  }
  uint32_t done = 0;
  for (size_t i = 0; i < nindex && done < sb_.fragments; i++) {
    uint64_t loc = le64(packed_ + i * 8);
    size_t got = 0;
    uint64_t next = 0;
    if (auto st = read_meta_block(loc, meta_, &got, &next); !st) {
      return st;
    }
    size_t n = got / 16;
    if (done + n > sb_.fragments) {
      n = sb_.fragments - done;
    }
    for (size_t j = 0; j < n; j++) {
      frags_[done + j].start = le64(meta_ + j * 16);
      frags_[done + j].size = le32(meta_ + j * 16 + 8);
    }
    done += static_cast<uint32_t>(n);
  }
  return done == sb_.fragments ? kok() : kerr(KError::Inval);
}

void SquashFs::remember(uint32_t ino, uint64_t ref) const {
  if (refs_ == nullptr || ino == 0) {
    return;
  }
  size_t i = ino % ref_slots_;
  for (size_t n = 0; n < ref_slots_; n++) {
    RefSlot& s = refs_[(i + n) % ref_slots_];
    if (s.ino == 0 || s.ino == ino) {
      s.ino = ino;
      s.ref = ref;
      return;
    }
  }
}

bool SquashFs::lookup_ref(uint32_t ino, uint64_t* ref) const {
  if (refs_ == nullptr || ino == 0 || ref == nullptr) {
    return false;
  }
  size_t i = ino % ref_slots_;
  for (size_t n = 0; n < ref_slots_; n++) {
    const RefSlot& s = refs_[(i + n) % ref_slots_];
    if (s.ino == 0) {
      return false;
    }
    if (s.ino == ino) {
      *ref = s.ref;
      return true;
    }
  }
  return false;
}

KStatus SquashFs::parse_inode(uint64_t ref, Inode* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  uint32_t block = static_cast<uint32_t>(ref >> 16);
  uint16_t offset = static_cast<uint16_t>(ref & 0xffffu);
  uint8_t raw[128];
  /* Read a generous header; symlink payload is fetched separately. */
  if (auto st = read_meta(sb_.inode_table_start, block, offset, raw, 64); !st) {
    return st;
  }
  memset(out, 0, sizeof(*out));
  out->type = le16(raw);
  out->mode = le16(raw + 2);
  out->uid_idx = le16(raw + 4);
  out->gid_idx = le16(raw + 6);
  out->mtime = le32(raw + 8);
  out->number = le32(raw + 12);
  const uint8_t* p = raw + 16;
  uint64_t body = (static_cast<uint64_t>(block) << 16) | (offset + 16);

  auto need = [&](size_t extra) -> KStatus {
    if (16 + extra <= sizeof(raw)) {
      return kok();
    }
    return kerr(KError::Inval);
  };

  switch (out->type) {
    case kInodeDir: {
      if (auto st = need(16); !st) {
        return st;
      }
      if (auto st = read_meta(sb_.inode_table_start, block, offset + 16, raw + 16,
                              16);
          !st) {
        return st;
      }
      out->dir_block = le32(p);
      out->nlink = le32(p + 4);
      /* On-disk size is the listing length plus 3. Values below 4 mean
       * the directory is empty and has no listing. */
      {
        uint16_t listed = le16(p + 8);
        out->dir_size = listed < 4 ? 0 : static_cast<uint32_t>(listed - 3);
      }
      out->dir_offset = le16(p + 10);
      out->parent = le32(p + 12);
      out->file_size = out->dir_size;
      break;
    }
    case kInodeExtDir: {
      if (auto st =
              read_meta(sb_.inode_table_start, block, offset + 16, raw + 16, 24);
          !st) {
        return st;
      }
      out->nlink = le32(p);
      {
        uint32_t listed = le32(p + 4);
        out->dir_size = listed < 4 ? 0 : listed - 3;
      }
      out->dir_block = le32(p + 8);
      out->parent = le32(p + 12);
      /* u16 index_count, u16 offset, u32 xattr */
      out->dir_offset = le16(p + 18);
      out->file_size = out->dir_size;
      break;
    }
    case kInodeFile: {
      if (auto st =
              read_meta(sb_.inode_table_start, block, offset + 16, raw + 16, 16);
          !st) {
        return st;
      }
      out->start_block = le32(p);
      out->frag_index = le32(p + 4);
      out->frag_offset = le32(p + 8);
      out->file_size = le32(p + 12);
      out->nlink = 1;
      break;
    }
    case kInodeExtFile: {
      uint8_t ext[40];
      if (auto st = read_meta(sb_.inode_table_start, block, offset + 16, ext, 40);
          !st) {
        return st;
      }
      out->start_block = le64(ext);
      out->file_size = le64(ext + 8);
      out->nlink = le32(ext + 20);
      out->frag_index = le32(ext + 24);
      out->frag_offset = le32(ext + 28);
      break;
    }
    case kInodeSymlink:
    case kInodeExtSymlink: {
      if (auto st =
              read_meta(sb_.inode_table_start, block, offset + 16, raw + 16, 8);
          !st) {
        return st;
      }
      out->nlink = le32(p);
      out->symlink_size = le32(p + 4);
      out->file_size = out->symlink_size;
      out->symlink_at = body + 8;
      if (out->type == kInodeExtSymlink) {
        /* nlink, symlink_size, xattr, then payload */
        uint8_t extra[4];
        if (auto st = read_meta(sb_.inode_table_start, block, offset + 24, extra,
                                4);
            !st) {
          return st;
        }
        out->symlink_at = body + 12;
      }
      break;
    }
    case kInodeBlk:
    case kInodeChr:
    case kInodeFifo:
    case kInodeSock: {
      if (auto st =
              read_meta(sb_.inode_table_start, block, offset + 16, raw + 16, 8);
          !st) {
        return st;
      }
      out->nlink = le32(p);
      out->rdev = le32(p + 4);
      break;
    }
    case kInodeExtBlk:
    case kInodeExtChr:
    case kInodeExtFifo:
    case kInodeExtSock: {
      if (auto st =
              read_meta(sb_.inode_table_start, block, offset + 16, raw + 16, 12);
          !st) {
        return st;
      }
      out->nlink = le32(p);
      out->rdev = le32(p + 4);
      break;
    }
    default:
      return kerr(KError::Inval);
  }

  if (out->type == kInodeFile || out->type == kInodeExtFile) {
    uint32_t full = sb_.block_size == 0
                        ? 0
                        : static_cast<uint32_t>(out->file_size / sb_.block_size);
    bool tail_in_frag =
        out->frag_index != 0xffffffffu &&
        (out->file_size % sb_.block_size) != 0;
    out->nblocks = tail_in_frag ? full : static_cast<uint32_t>(
                                             (out->file_size + sb_.block_size - 1) /
                                             sb_.block_size);
    uint16_t hdr = out->type == kInodeFile ? 32 : 56;
    out->blocks_at = (static_cast<uint64_t>(block) << 16) | (offset + hdr);
  }
  remember(out->number, ref);
  return kok();
}

KStatus SquashFs::find_ref(uint32_t ino, uint64_t* ref) const {
  if (lookup_ref(ino, ref)) {
    return kok();
  }
  /* Walk from the root until the inode number appears. */
  struct Frame {
    uint32_t ino;
    uint64_t ref;
  };
  Frame stack[32];
  int sp = 0;
  stack[sp++] = {root_ino_, root_ref_};
  while (sp > 0) {
    Frame cur = stack[--sp];
    Inode in{};
    if (auto st = parse_inode(cur.ref, &in); !st) {
      return st;
    }
    if (in.number == ino) {
      *ref = cur.ref;
      return kok();
    }
    if (in.type != kInodeDir && in.type != kInodeExtDir) {
      continue;
    }
    size_t cursor = 0;
    for (;;) {
      char name[VFS_COMP_MAX + 1];
      uint32_t child = 0;
      uint16_t type = 0;
      uint64_t cref = 0;
      auto st = walk_dir(in, &cursor, name, sizeof(name), &child, &type, &cref);
      if (!st) {
        return kerr(st.error());
      }
      if (child == 0) {
        break;
      }
      remember(child, cref);
      if (child == ino) {
        *ref = cref;
        return kok();
      }
      if ((type == kInodeDir || type == kInodeExtDir) && sp < 32) {
        stack[sp++] = {child, cref};
      }
    }
  }
  return kerr(KError::NotFound);
}

KStatus SquashFs::inode_by_id(FsNodeId id, Inode* out) const {
  uint64_t ref = 0;
  if (auto st = find_ref(id, &ref); !st) {
    return st;
  }
  return parse_inode(ref, out);
}

uint32_t SquashFs::uid_of(uint16_t idx) const {
  if (ids_ == nullptr || idx >= sb_.no_ids) {
    return 0;
  }
  return ids_[idx];
}

uint32_t SquashFs::gid_of(uint16_t idx) const {
  return uid_of(idx);
}

uint32_t SquashFs::vfs_mode(const Inode& in) const {
  uint32_t mode = in.mode & 07777u;
  switch (in.type) {
    case kInodeDir:
    case kInodeExtDir:
      return mode | VFS_S_IFDIR;
    case kInodeFile:
    case kInodeExtFile:
      return mode | VFS_S_IFREG;
    case kInodeSymlink:
    case kInodeExtSymlink:
      return mode | VFS_S_IFLNK;
    case kInodeBlk:
    case kInodeExtBlk:
      return mode | VFS_S_IFBLK;
    case kInodeChr:
    case kInodeExtChr:
      return mode | VFS_S_IFCHR;
    case kInodeFifo:
    case kInodeExtFifo:
      return mode | VFS_S_IFIFO;
    case kInodeSock:
    case kInodeExtSock:
      return mode | VFS_S_IFSOCK;
    default:
      return mode;
  }
}

uint32_t SquashFs::dirent_type(uint16_t sq_type) const {
  switch (sq_type) {
    case kInodeDir:
    case kInodeExtDir:
      return VFS_DT_DIR;
    case kInodeFile:
    case kInodeExtFile:
      return VFS_DT_REG;
    case kInodeSymlink:
    case kInodeExtSymlink:
      return VFS_DT_LNK;
    case kInodeChr:
    case kInodeExtChr:
      return VFS_DT_CHR;
    case kInodeBlk:
    case kInodeExtBlk:
      return VFS_DT_BLK;
    case kInodeFifo:
    case kInodeExtFifo:
      return VFS_DT_FIFO;
    default:
      return VFS_DT_UNKNOWN;
  }
}

KStatus SquashFs::read_dir_bytes(const Inode& dir, size_t pos, void* dst,
                                 size_t n) const {
  uint32_t rel =
      static_cast<uint32_t>(dir.dir_offset) + static_cast<uint32_t>(pos);
  uint64_t disk = sb_.directory_table_start + dir.dir_block;
  uint32_t skip_blocks = rel / SQUASHFS_METADATA_SIZE;
  uint16_t skip_off = static_cast<uint16_t>(rel % SQUASHFS_METADATA_SIZE);
  for (uint32_t i = 0; i < skip_blocks; i++) {
    size_t got = 0;
    uint64_t next = 0;
    if (auto st = read_meta_block(disk, meta_, &got, &next); !st) {
      return st;
    }
    disk = next;
  }
  return read_meta(disk, 0, skip_off, dst, n);
}

void SquashFs::drop_dir_cache() const {
  if (dir_cache_ != nullptr) {
    size_t n = (dir_cache_cap_ + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t i = 0; i < n; i++) {
      pmm.free(dir_cache_ + i * PAGE_SIZE);
    }
  }
  dir_cache_ = nullptr;
  dir_cache_ino_ = 0;
  dir_cache_len_ = 0;
  dir_cache_cap_ = 0;
}

KStatus SquashFs::cache_dir(const Inode& dir) const {
  if (dir_cache_ != nullptr && dir_cache_ino_ == dir.number &&
      dir_cache_len_ == dir.dir_size) {
    return kok();
  }
  drop_dir_cache();
  dir_cache_ino_ = dir.number;
  dir_cache_len_ = dir.dir_size;
  if (dir.dir_size == 0) {
    return kok();
  }
  size_t pages = (dir.dir_size + PAGE_SIZE - 1) / PAGE_SIZE;
  auto buf = pmm.alloc_contiguous(pages);
  if (!buf) {
    drop_dir_cache();
    return kerr(KError::Nomem);
  }
  dir_cache_ = static_cast<uint8_t*>(*buf);
  dir_cache_cap_ = pages * PAGE_SIZE;
  if (auto st = read_dir_bytes(dir, 0, dir_cache_, dir.dir_size); !st) {
    drop_dir_cache();
    return st;
  }
  return kok();
}

KStatus SquashFs::walk_dir(const Inode& dir, size_t* cursor, char* name_out,
                           size_t name_cap, uint32_t* ino_out,
                           uint16_t* type_out, uint64_t* ref_out) const {
  if (cursor == nullptr) {
    return kerr(KError::Inval);
  }
  /* Cursor is an entry index. Resume by scanning from the start of the
   * listing so a later header or mid-header offset cannot be mistaken
   * for a directory header. */
  if (auto st = cache_dir(dir); !st) {
    return st;
  }
  size_t skip = *cursor;
  size_t seen = 0;
  size_t pos = 0;
  while (pos < dir.dir_size) {
    if (pos + 12 > dir.dir_size) {
      return kerr(KError::Inval);
    }
    const uint8_t* hdr = dir_cache_ + pos;
    uint32_t count = le32(hdr) + 1;
    uint32_t inode_base_block = le32(hdr + 4);
    uint32_t inode_base = le32(hdr + 8);
    pos += 12;
    if (count == 0 || count > 256) {
      return kerr(KError::Inval);
    }
    for (uint32_t e = 0; e < count; e++) {
      if (pos + 8 > dir.dir_size) {
        return kerr(KError::Inval);
      }
      const uint8_t* eh = dir_cache_ + pos;
      uint16_t inode_off = le16(eh);
      int16_t delta = static_cast<int16_t>(le16(eh + 2));
      uint16_t type = le16(eh + 4);
      uint16_t nlen = static_cast<uint16_t>(le16(eh + 6) + 1);
      pos += 8;
      if (nlen == 0 || nlen > VFS_COMP_MAX || pos + nlen > dir.dir_size) {
        return kerr(KError::Inval);
      }
      char name[VFS_COMP_MAX + 1];
      memcpy(name, dir_cache_ + pos, nlen);
      name[nlen] = '\0';
      pos += nlen;
      uint32_t child = static_cast<uint32_t>(static_cast<int32_t>(inode_base) +
                                             static_cast<int32_t>(delta));
      uint64_t cref =
          (static_cast<uint64_t>(inode_base_block) << 16) | inode_off;
      remember(child, cref);
      if (seen == skip) {
        *cursor = seen + 1;
        if (name_out != nullptr) {
          if (nlen + 1 > name_cap) {
            return kerr(KError::Nomem);
          }
          memcpy(name_out, name, nlen + 1);
        }
        if (ino_out != nullptr) {
          *ino_out = child;
        }
        if (type_out != nullptr) {
          *type_out = type;
        }
        if (ref_out != nullptr) {
          *ref_out = cref;
        }
        return kok();
      }
      seen++;
    }
  }
  *cursor = seen;
  if (ino_out != nullptr) {
    *ino_out = 0;
  }
  return kok();
}

KStatus SquashFs::read_data_block(uint64_t disk_off, uint32_t packed,
                                  uint8_t* dst, size_t want) const {
  bool uncompressed = (packed & 0x01000000u) != 0 ||
                      (sb_.flags & kFlagUncompressedData) != 0;
  uint32_t sz = packed & 0x00ffffffu;
  if (sz == 0) {
    memset(dst, 0, want);
    return kok();
  }
  if (sz > sb_.block_size || packed_ == nullptr) {
    return kerr(KError::Inval);
  }
  if (auto st = read_at(disk_off, packed_, sz); !st) {
    return st;
  }
  size_t got = 0;
  uint8_t* out = data_;
  size_t cap = sb_.block_size;
  if (uncompressed) {
    if (sz > want && want < sb_.block_size) {
      /* Fragment tails can be shorter than a full block. */
    }
    if (sz > cap) {
      return kerr(KError::Inval);
    }
    memcpy(dst, packed_, sz);
    if (sz < want) {
      memset(dst + sz, 0, want - sz);
    }
    return kok();
  }
  if (auto st = decompress(packed_, sz, out, cap, &got, false); !st) {
    return st;
  }
  if (got > want) {
    got = want;
  }
  memcpy(dst, out, got);
  if (got < want) {
    memset(dst + got, 0, want - got);
  }
  return kok();
}

KStatus SquashFs::read_file_bytes(const Inode& in, size_t offset, void* dst,
                                  size_t len, size_t* done) const {
  if (done == nullptr || dst == nullptr) {
    return kerr(KError::Inval);
  }
  *done = 0;
  if (offset >= in.file_size || len == 0) {
    return kok();
  }
  if (len > in.file_size - offset) {
    len = static_cast<size_t>(in.file_size - offset);
  }
  auto* out = static_cast<uint8_t*>(dst);
  uint64_t disk = in.start_block;
  /* Skip data blocks before the first needed block, advancing the disk
   * cursor by each packed size. */
  uint32_t first = sb_.block_size == 0
                       ? 0
                       : static_cast<uint32_t>(offset / sb_.block_size);
  for (uint32_t b = 0; b < in.nblocks; b++) {
    uint8_t szb[4];
    uint32_t block = static_cast<uint32_t>(in.blocks_at >> 16);
    uint16_t off = static_cast<uint16_t>((in.blocks_at & 0xffffu) + b * 4);
    if (auto st = read_meta(sb_.inode_table_start, block, off, szb, 4); !st) {
      return st;
    }
    uint32_t packed = le32(szb);
    uint32_t ondisk = packed & 0x00ffffffu;
    if (b < first) {
      disk += ondisk;
      continue;
    }
    size_t want = sb_.block_size;
    uint64_t block_off = static_cast<uint64_t>(b) * sb_.block_size;
    if (block_off + want > in.file_size) {
      want = static_cast<size_t>(in.file_size - block_off);
    }
    if (auto st = read_data_block(disk, packed, data_, want); !st) {
      return st;
    }
    disk += ondisk;
    size_t boff = 0;
    if (offset > block_off) {
      boff = static_cast<size_t>(offset - block_off);
    }
    size_t chunk = want - boff;
    if (chunk > len - *done) {
      chunk = len - *done;
    }
    memcpy(out + *done, data_ + boff, chunk);
    *done += chunk;
    if (*done >= len) {
      return kok();
    }
  }
  if (*done < len && in.frag_index != 0xffffffffu && frags_ != nullptr &&
      in.frag_index < sb_.fragments) {
    const Frag& fr = frags_[in.frag_index];
    size_t tail = static_cast<size_t>(in.file_size % sb_.block_size);
    bool unfrag = (fr.size & 0x01000000u) != 0 ||
                  (sb_.flags & kFlagUncompressedFragments) != 0;
    uint32_t packed = fr.size;
    if (unfrag) {
      packed |= 0x01000000u;
    }
    if (auto st = read_data_block(fr.start, packed, data_, sb_.block_size); !st) {
      return st;
    }
    size_t frag_off = in.frag_offset;
    size_t file_tail_off =
        static_cast<size_t>(in.file_size - tail);
    size_t start = offset > file_tail_off ? offset - file_tail_off : 0;
    size_t chunk = tail - start;
    if (chunk > len - *done) {
      chunk = len - *done;
    }
    memcpy(out + *done, data_ + frag_off + start, chunk);
    *done += chunk;
  }
  return kok();
}

void SquashFs::unmount() {
  auto free_pages = [](void* p, size_t bytes) {
    if (p == nullptr) {
      return;
    }
    size_t n = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    auto* b = static_cast<uint8_t*>(p);
    for (size_t i = 0; i < n; i++) {
      pmm.free(b + i * PAGE_SIZE);
    }
  };
  if (ids_ != nullptr) {
    free_pages(ids_, static_cast<size_t>(sb_.no_ids) * 4);
    ids_ = nullptr;
  }
  if (frags_ != nullptr) {
    free_pages(frags_, static_cast<size_t>(sb_.fragments) * sizeof(Frag));
    frags_ = nullptr;
  }
  if (refs_ != nullptr) {
    free_pages(refs_, ref_slots_ * sizeof(RefSlot));
    refs_ = nullptr;
  }
  if (meta_ != nullptr) {
    free_pages(meta_, SQUASHFS_METADATA_SIZE);
    meta_ = nullptr;
  }
  if (data_ != nullptr) {
    free_pages(data_, sb_.block_size == 0 ? PAGE_SIZE : sb_.block_size);
    data_ = nullptr;
  }
  if (packed_ != nullptr) {
    size_t packed_sz = sb_.block_size < SQUASHFS_METADATA_SIZE
                           ? SQUASHFS_METADATA_SIZE
                           : sb_.block_size;
    free_pages(packed_, packed_sz);
    packed_ = nullptr;
  }
  if (bounce_ != nullptr) {
    pmm.free(bounce_);
    bounce_ = nullptr;
  }
  drop_dir_cache();
  meta_cache_valid_ = false;
  meta_cache_off_ = 0;
  meta_cache_next_ = 0;
  meta_cache_len_ = 0;
  dev_ = nullptr;
  root_ino_ = 0;
  root_ref_ = 0;
  sb_ = {};
}

KStatus SquashFs::mount(BlockDevice& dev) {
  unmount();
  if (!probe_super(dev)) {
    return kerr(KError::Inval);
  }
  uint8_t raw[96];
  dev_ = &dev;
  auto bounce = pmm.alloc();
  if (!bounce) {
    unmount();
    return kerr(KError::Nomem);
  }
  bounce_ = static_cast<uint8_t*>(*bounce);
  if (auto st = read_at(0, raw, sizeof(raw)); !st) {
    unmount();
    return st;
  }
  sb_.magic = le32(raw);
  sb_.inodes = le32(raw + 4);
  sb_.mkfs_time = le32(raw + 8);
  sb_.block_size = le32(raw + 12);
  sb_.fragments = le32(raw + 16);
  sb_.compression = le16(raw + 20);
  sb_.block_log = le16(raw + 22);
  sb_.flags = le16(raw + 24);
  sb_.no_ids = le16(raw + 26);
  sb_.s_major = le16(raw + 28);
  sb_.s_minor = le16(raw + 30);
  sb_.root_inode = le64(raw + 32);
  sb_.bytes_used = le64(raw + 40);
  sb_.id_table_start = le64(raw + 48);
  sb_.xattr_id_table_start = le64(raw + 56);
  sb_.inode_table_start = le64(raw + 64);
  sb_.directory_table_start = le64(raw + 72);
  sb_.fragment_table_start = le64(raw + 80);
  sb_.lookup_table_start = le64(raw + 88);
  if (sb_.s_major != SQUASHFS_MAJOR || sb_.block_size < 4096 ||
      sb_.block_size > 1024 * 1024 ||
      (sb_.block_size & (sb_.block_size - 1)) != 0) {
    unmount();
    return kerr(KError::Inval);
  }
  if (sb_.compression != SQUASHFS_COMP_GZIP &&
      (sb_.flags & kFlagUncompressedData) == 0) {
    printf("squashfs: compressor %u is not supported\n", sb_.compression);
    unmount();
    return kerr(KError::Notsup);
  }

  auto alloc_buf = [](size_t bytes) -> uint8_t* {
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    auto p = pmm.alloc_contiguous(pages);
    if (!p) {
      return nullptr;
    }
    return static_cast<uint8_t*>(*p);
  };
  meta_ = alloc_buf(SQUASHFS_METADATA_SIZE);
  data_ = alloc_buf(sb_.block_size);
  size_t packed_sz = sb_.block_size < SQUASHFS_METADATA_SIZE
                         ? SQUASHFS_METADATA_SIZE
                         : sb_.block_size;
  packed_ = alloc_buf(packed_sz);
  refs_ = reinterpret_cast<RefSlot*>(alloc_buf(kRefSlots * sizeof(RefSlot)));
  ref_slots_ = kRefSlots;
  if (meta_ == nullptr || data_ == nullptr || packed_ == nullptr ||
      refs_ == nullptr) {
    unmount();
    return kerr(KError::Nomem);
  }
  memset(refs_, 0, kRefSlots * sizeof(RefSlot));
  if (auto st = load_ids(); !st) {
    unmount();
    return st;
  }
  if (auto st = load_fragments(); !st) {
    unmount();
    return st;
  }
  root_ref_ = sb_.root_inode;
  Inode root{};
  if (auto st = parse_inode(root_ref_, &root); !st) {
    unmount();
    return st;
  }
  if (root.type != kInodeDir && root.type != kInodeExtDir) {
    unmount();
    return kerr(KError::Inval);
  }
  root_ino_ = root.number;
  printf("squashfs: %u inodes, %u byte blocks\n", sb_.inodes, sb_.block_size);
  return kok();
}

KResult<FsNodeId> SquashFs::lookup_at(FsNodeId dir, std::string_view name) const {
  FsLockScope fs_scope(fs_lock_);
  if (name.empty() || name == ".") {
    return dir;
  }
  Inode in{};
  if (auto st = inode_by_id(dir, &in); !st) {
    return kerr_t<FsNodeId>(st.error());
  }
  if (name == "..") {
    return in.parent == 0 ? dir : in.parent;
  }
  if (in.type != kInodeDir && in.type != kInodeExtDir) {
    return kerr_t<FsNodeId>(KError::Inval);
  }
  size_t cursor = 0;
  for (;;) {
    char got[VFS_COMP_MAX + 1];
    uint32_t child = 0;
    auto st = walk_dir(in, &cursor, got, sizeof(got), &child, nullptr, nullptr);
    if (!st) {
      return kerr_t<FsNodeId>(st.error());
    }
    if (child == 0) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    if (name == got) {
      return child;
    }
  }
}

KStatus SquashFs::mkdir_at(FsNodeId, std::string_view) {
  return kerr(KError::Notsup);
}
KResult<FsNodeId> SquashFs::create_file_at(FsNodeId, std::string_view) {
  return kerr_t<FsNodeId>(KError::Notsup);
}
KResult<FsNodeId> SquashFs::create_special_at(FsNodeId, std::string_view,
                                              uint32_t, uint32_t) {
  return kerr_t<FsNodeId>(KError::Notsup);
}
KResult<FsNodeId> SquashFs::create_symlink_at(FsNodeId, std::string_view,
                                              std::string_view) {
  return kerr_t<FsNodeId>(KError::Notsup);
}
KStatus SquashFs::hardlink_at(FsNodeId, std::string_view, FsNodeId) {
  return kerr(KError::Notsup);
}
KStatus SquashFs::unlink_at(FsNodeId, std::string_view) {
  return kerr(KError::Notsup);
}
KStatus SquashFs::truncate(FsNodeId, uint32_t) { return kerr(KError::Notsup); }
KStatus SquashFs::set_mode(FsNodeId, uint32_t) { return kerr(KError::Notsup); }
KStatus SquashFs::set_mtime(FsNodeId, int64_t) { return kerr(KError::Notsup); }
KStatus SquashFs::set_owner(FsNodeId, uint32_t, uint32_t, bool, bool) {
  return kerr(KError::Notsup);
}

KStatus SquashFs::inode_status(FsNodeId id, DaveWireStatus* out) const {
  FsLockScope fs_scope(fs_lock_);
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  Inode in{};
  if (auto st = inode_by_id(id, &in); !st) {
    return st;
  }
  memset(out, 0, sizeof(*out));
  out->inode = in.number;
  out->size = in.file_size;
  out->hard_link_count = in.nlink;
  int64_t ns = static_cast<int64_t>(in.mtime) * 1000000000ll;
  out->access_time_ns = ns;
  out->modification_time_ns = ns;
  out->status_change_time_ns = ns;
  out->mode = vfs_mode(in);
  out->uid = static_cast<uint16_t>(uid_of(in.uid_idx));
  out->gid = static_cast<uint16_t>(gid_of(in.gid_idx));
  out->rdev = in.rdev;
  return kok();
}

KStatus SquashFs::statfs(DaveOsStatFs* out) const {
  FsLockScope fs_scope(fs_lock_);
  if (out == nullptr || !mounted()) {
    return kerr(KError::Inval);
  }
  memset(out, 0, sizeof(*out));
  out->bsize = sb_.block_size;
  out->blocks = sb_.block_size == 0
                    ? 0
                    : static_cast<uint32_t>((sb_.bytes_used + sb_.block_size - 1) /
                                            sb_.block_size);
  out->files = sb_.inodes;
  memcpy(out->fstype, "squashfs", 9);
  return kok();
}

uint32_t SquashFs::inode_mode(FsNodeId id) const {
  FsLockScope fs_scope(fs_lock_);
  Inode in{};
  if (!inode_by_id(id, &in)) {
    return 0;
  }
  return vfs_mode(in);
}

uint32_t SquashFs::inode_rdev(FsNodeId id) const {
  FsLockScope fs_scope(fs_lock_);
  Inode in{};
  if (!inode_by_id(id, &in)) {
    return 0;
  }
  return in.rdev;
}

KResult<size_t> SquashFs::child_name(FsNodeId dir, FsNodeId child, char* out,
                                     size_t out_len) const {
  FsLockScope fs_scope(fs_lock_);
  if (out == nullptr || out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  Inode in{};
  if (auto st = inode_by_id(dir, &in); !st) {
    return kerr_t<size_t>(st.error());
  }
  size_t cursor = 0;
  for (;;) {
    char name[VFS_COMP_MAX + 1];
    uint32_t ino = 0;
    auto st = walk_dir(in, &cursor, name, sizeof(name), &ino, nullptr, nullptr);
    if (!st) {
      return kerr_t<size_t>(st.error());
    }
    if (ino == 0) {
      return kerr_t<size_t>(KError::NotFound);
    }
    if (ino == child) {
      size_t n = strlen(name);
      if (n + 1 > out_len) {
        return kerr_t<size_t>(KError::Nomem);
      }
      memcpy(out, name, n + 1);
      return n;
    }
  }
}

KResult<size_t> SquashFs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                      size_t len) const {
  FsLockScope fs_scope(fs_lock_);
  Inode in{};
  if (auto st = inode_by_id(id, &in); !st) {
    return kerr_t<size_t>(st.error());
  }
  if (in.type == kInodeSymlink || in.type == kInodeExtSymlink) {
    if (offset >= in.symlink_size) {
      return size_t{0};
    }
    size_t n = in.symlink_size - offset;
    if (n > len) {
      n = len;
    }
    uint32_t block = static_cast<uint32_t>(in.symlink_at >> 16);
    uint16_t off =
        static_cast<uint16_t>((in.symlink_at & 0xffffu) + offset);
    if (auto st = read_meta(sb_.inode_table_start, block, off, kbuf, n); !st) {
      return kerr_t<size_t>(st.error());
    }
    return n;
  }
  if (in.type != kInodeFile && in.type != kInodeExtFile) {
    return kerr_t<size_t>(KError::Inval);
  }
  /* read_file_bytes uses data_ as a full-block scratch; copy out in chunks
   * that fit. For kernel reads larger than one block, loop. */
  auto* dst = static_cast<uint8_t*>(kbuf);
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sb_.block_size) {
      chunk = sb_.block_size;
    }
    size_t got = 0;
    if (auto st = read_file_bytes(in, offset + done, dst + done, chunk, &got);
        !st) {
      return kerr_t<size_t>(st.error());
    }
    if (got == 0) {
      break;
    }
    done += got;
  }
  return done;
}

KResult<int64_t> SquashFs::read(FsNodeId id, size_t offset, uintptr_t user_buf,
                                size_t len) const {
  if (len == 0) {
    return int64_t{0};
  }
  size_t done = 0;
  while (done < len) {
    uint8_t buf[512];
    size_t chunk = len - done;
    if (chunk > sizeof(buf)) {
      chunk = sizeof(buf);
    }
    auto n = read_kernel(id, offset + done, buf, chunk);
    if (!n) {
      return kerr_t<int64_t>(n.error());
    }
    if (*n == 0) {
      break;
    }
    if (!UAccess::copyout(user_buf + done, buf, *n)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    done += *n;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> SquashFs::write(FsNodeId, size_t, uintptr_t, size_t) {
  return kerr_t<int64_t>(KError::Notsup);
}
KResult<size_t> SquashFs::write_kernel(FsNodeId, size_t, const void*, size_t) {
  return kerr_t<size_t>(KError::Notsup);
}

KResult<int64_t> SquashFs::readdir(FsNodeId dir, size_t* offset,
                                   DaveGuestDirEntry* out) const {
  FsLockScope fs_scope(fs_lock_);
  if (offset == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Inode in{};
  if (auto st = inode_by_id(dir, &in); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if (in.type != kInodeDir && in.type != kInodeExtDir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  size_t cursor = *offset;
  char name[VFS_COMP_MAX + 1];
  uint32_t child = 0;
  uint16_t type = 0;
  auto st = walk_dir(in, &cursor, name, sizeof(name), &child, &type, nullptr);
  if (!st) {
    return kerr_t<int64_t>(st.error());
  }
  *offset = cursor;
  if (child == 0) {
    return int64_t{0};
  }
  DaveGuestDirEntry entry{};
  memset(&entry, 0, sizeof(entry));
  entry.type = dirent_type(type);
  size_t n = strlen(name);
  if (n >= VFS_GUEST_DIR_NAME_MAX) {
    n = VFS_GUEST_DIR_NAME_MAX - 1;
  }
  memcpy(entry.name, name, n);
  entry.name[n] = '\0';
  if (out == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  *out = entry;
  return int64_t{1};
}
