#include "ext4.h"

#include "ext4_platform.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint32_t kJbd2Magic = 0xC03B3998u;
constexpr uint32_t kJbd2Descriptor = 1u;
constexpr uint32_t kJbd2Commit = 2u;
constexpr uint32_t kJbd2SuperV2 = 4u;
constexpr uint16_t kJbd2FlagEscape = 1u;
constexpr uint16_t kJbd2FlagSameUuid = 2u;
constexpr uint16_t kJbd2FlagLastTag = 8u;

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

void put_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

uint32_t get_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint16_t get_be16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

}  // namespace

uint32_t Ext4Fs::journal_next(uint32_t logical) const {
  uint32_t next = logical + 1;
  if (next >= journal_len_) {
    next = 1;
  }
  return next;
}

KStatus Ext4Fs::journal_map(uint32_t logical, uint32_t* phys) const {
  if (phys == nullptr || logical >= journal_len_) {
    return kerr(KError::Inval);
  }
#ifdef DAVEOS_EXT4_SERVICE
  /* Pinned at open: replay may itself checkpoint the journal's inode table. */
  *phys = journal_base_ + logical;
#else
  Ext4Inode in{};
  if (auto st = read_inode(EXT4_JOURNAL_INO, &in); !st) {
    return st;
  }
  ExtentRun run{};
  if (auto st = extent_lookup(in, logical, 1, &run); !st) {
    return st;
  }
  if (run.phys_block == 0) {
    return kerr(KError::Inval);
  }
  *phys = run.phys_block;
#endif
  return kok();
}

KStatus Ext4Fs::journal_read(uint32_t logical, void* dst) const {
  uint32_t phys = 0;
  if (auto st = journal_map(logical, &phys); !st) {
    return st;
  }
  return read_fs_blocks(phys, 1, dst);
}

KStatus Ext4Fs::journal_write(uint32_t logical, const void* src) {
  uint32_t phys = 0;
  if (auto st = journal_map(logical, &phys); !st) {
    return st;
  }
  return write_fs_blocks_home(phys, 1, src);
}

KStatus Ext4Fs::write_fs_blocks_home(uint32_t fs_block, uint32_t count,
                                     const void* src) {
#ifdef DAVEOS_EXT4_SERVICE
  if (io_error_ != KError::Ok) return kerr(io_error_);
#endif
  if (dev_ == nullptr || src == nullptr || count == 0) {
    return kerr(KError::Inval);
  }
  if (fs_block >= total_blocks_ || count > total_blocks_ - fs_block) {
    return kerr(KError::Inval);
  }
  uint32_t sector = fs_block * sectors_per_block_;
  uint32_t nsec = count * sectors_per_block_;
  auto st = dev_->write_sectors(sector, nsec, src);
  for (uint32_t i = 0; i < count; i++) {
    if (st) {
      cache_put(fs_block + i, static_cast<const uint8_t*>(src) + i * block_size_);
    } else {
      cache_invalidate(fs_block + i);
    }
  }
  return st;
}

KStatus Ext4Fs::journal_log_block(uint32_t home, const uint8_t* src) {
#ifdef DAVEOS_EXT4_SERVICE
  if (io_error_ != KError::Ok) return kerr(io_error_);
  if (home >= journal_base_ && home - journal_base_ < journal_len_)
    return kerr(KError::Inval);
#endif
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  for (int i = 0; i < txn_n_; i++) {
    if (txn_[i].home == home) {
      memcpy(txn_[i].data, src, block_size_);
      cache_put(home, txn_[i].data);
      return kok();
    }
  }
  /* Leave room for the superblock, descriptor and commit, even on a small
   * mkext4 volume. Checkpointing can reuse the source cache/scratch page. */
  if (txn_n_ >= static_cast<int>(k_txn_max) ||
      static_cast<uint32_t>(txn_n_) + 3 >= journal_len_) {
#ifdef DAVEOS_EXT4_SERVICE
    // One bounded RPC is one transaction. Never expose a partial update
    // before transact() can decide whether to commit it.
    return kerr(KError::Nomem);
#else
    auto saved = ext4_platform::allocate(1, false);
    if (!saved) return kerr(saved.error());
    memcpy(*saved, src, block_size_);
    int depth = txn_depth_;
    txn_depth_ = 1;
    if (auto st = journal_commit(); !st) {
      ext4_platform::release(*saved);
      txn_depth_ = depth;
      return st;
    }
    txn_depth_ = depth;
    txn_open_ = true;
    memcpy(txn_[0].data, *saved, block_size_);
    ext4_platform::release(*saved);
    txn_[0].home = home;
    txn_n_ = 1;
    cache_put(home, txn_[0].data);
    return kok();
#endif
  }
  if (txn_[txn_n_].data == nullptr) {
    auto page = ext4_platform::allocate();
    if (!page) {
      return kerr(KError::Nomem);
    }
    txn_[txn_n_].data = static_cast<uint8_t*>(*page);
  }
  txn_[txn_n_].home = home;
  memcpy(txn_[txn_n_].data, src, block_size_);
  cache_put(home, txn_[txn_n_].data);
  txn_n_++;
  return kok();
}

void Ext4Fs::journal_begin() {
#ifdef DAVEOS_EXT4_SERVICE
  if (io_error_ != KError::Ok) return;
#endif
  if (!journal_ || journal_replaying_) {
    return;
  }
  if (txn_depth_++ == 0) {
    txn_open_ = true;
    txn_n_ = 0;
  }
}

KStatus Ext4Fs::journal_commit() {
#ifdef DAVEOS_EXT4_SERVICE
  /* JournalScope's destructor cannot return an error. Never retry or
   * overwrite a possibly committed record after an I/O failure: sync()
   * reports the original error until the daemon tears down this mount. */
  if (io_error_ != KError::Ok) return kerr(io_error_);
  auto st = commit_transaction();
  if (!st) io_error_ = st.error();
  return st;
#else
  return commit_transaction();
#endif
}

KStatus Ext4Fs::commit_transaction() {
  if (!journal_ || journal_replaying_) {
    return kok();
  }
  if (txn_depth_ > 0) {
    txn_depth_--;
  }
  if (txn_depth_ > 0) {
    return kok();
  }
  txn_open_ = false;
  if (txn_n_ == 0) {
    return kok();
  }
  if (journal_io_ == nullptr) {
    return kerr(KError::Nomem);
  }

  auto mark_dirty = [&]() -> KStatus {
    if (auto st = journal_read(0, journal_io_); !st) return st;
    put_be32(journal_io_ + 0x14, 1); /* s_first */
    put_be32(journal_io_ + 0x18, journal_seq_);
    put_be32(journal_io_ + 0x1C, 1); /* s_start */
    if (auto st = journal_write(0, journal_io_); !st) return st;
    return dev_->flush();
  };
#ifdef DAVEOS_EXT4_SERVICE
  /* This is a single-transaction log. Invalidate both old headers before
   * exposing s_start, including a stale commit at the new transaction's end. */
  memset(journal_io_, 0, block_size_);
  if (auto st = journal_write(1, journal_io_); !st) return st;
  if (auto st = journal_write(2 + txn_n_, journal_io_); !st) return st;
  if (auto st = dev_->flush(); !st) return st;
#else
  if (auto st = mark_dirty(); !st) return st;
#endif

  /* One descriptor, the logged blocks, then a commit record. */
  memset(journal_io_, 0, block_size_);
  put_be32(journal_io_, kJbd2Magic);
  put_be32(journal_io_ + 4, kJbd2Descriptor);
  put_be32(journal_io_ + 8, journal_seq_);
#ifndef DAVEOS_EXT4_SERVICE
  /* Preserve the kernel's initial descriptor write before reusing the data
   * blocks. EL0 already invalidated the previous descriptor before s_start. */
  if (auto st = journal_write(1, journal_io_); !st) return st;
#endif
  uint32_t tag_off = 12;
  uint32_t log = 2;

  for (int i = 0; i < txn_n_; i++) {
    auto* data = txn_[i].data;
    uint16_t flags = kJbd2FlagSameUuid;
    if (i + 1 == txn_n_) {
      flags = static_cast<uint16_t>(flags | kJbd2FlagLastTag);
    }
    if (get_be32(data) == kJbd2Magic) {
      memset(data, 0, 4);
      flags = static_cast<uint16_t>(flags | kJbd2FlagEscape);
    }
    auto st = journal_write(log, data);
    if (flags & kJbd2FlagEscape) put_be32(data, kJbd2Magic);
    if (!st) return st;
    put_be32(journal_io_ + tag_off, txn_[i].home);
    put_be16(journal_io_ + tag_off + 4, 0);
    put_be16(journal_io_ + tag_off + 6, flags);
    tag_off += 8;
    log = journal_next(log);
  }
  /* Publish only a complete descriptor; a partial list has no LAST_TAG. */
  if (auto st = journal_write(1, journal_io_); !st) return st;
#ifdef DAVEOS_EXT4_SERVICE
  /* A torn descriptor can have a valid header but no complete tag list.
   * Keep it unreachable until the entire log body is durable. The dirty
   * marker itself must still reach disk before the commit record. */
  if (auto st = dev_->flush(); !st) return st;
  if (auto st = mark_dirty(); !st) return st;
#endif

  memset(journal_io_, 0, block_size_);
  put_be32(journal_io_, kJbd2Magic);
  put_be32(journal_io_ + 4, kJbd2Commit);
  put_be32(journal_io_ + 8, journal_seq_);
  if (auto st = journal_write(log, journal_io_); !st) {
    return st;
  }
  if (auto st = dev_->flush(); !st) {
    return st;
  }

  for (int i = 0; i < txn_n_; i++) {
    if (auto st = write_fs_blocks_home(txn_[i].home, 1, txn_[i].data); !st) {
      return st;
    }
  }
  if (auto st = dev_->flush(); !st) {
    return st;
  }

  if (auto st = journal_read(0, journal_io_); !st) {
    return st;
  }
  put_be32(journal_io_ + 0x1C, 0); /* s_start: clean */
  if (++journal_seq_ == 0) journal_seq_ = 1;
  put_be32(journal_io_ + 0x18, journal_seq_);
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
  txn_n_ = 0;
  journal_head_ = 1;
  return kok();
}

#ifdef DAVEOS_EXT4_SERVICE
/* Recovery can update allocation counts and other inodes sharing inode 8's
 * block, but it cannot change the geometry we just used to locate the log. */
KStatus Ext4Fs::validate_replay(uint32_t home, const uint8_t* data) const {
  if (home == 0) {
    Ext4SuperBlock candidate{};
    memcpy(&candidate, data + EXT4_SUPERBLOCK_OFFSET, sizeof(candidate));
    if (candidate.s_free_blocks_count_lo > total_blocks_ ||
        candidate.s_free_inodes_count > sb_->s_inodes_count)
      return kerr(KError::Inval);
    candidate.s_free_blocks_count_lo = sb_->s_free_blocks_count_lo;
    candidate.s_free_inodes_count = sb_->s_free_inodes_count;
    if (memcmp(&candidate, sb_, sizeof(candidate))) return kerr(KError::Inval);
  } else if (home < bitmap_block(0)) {
    uint32_t group = (home - 1) * (block_size_ / desc_size_);
    for (uint32_t off = 0; off < block_size_ && group < num_groups_;
         off += desc_size_, ++group) {
      Ext4GroupDesc gd{};
      memcpy(&gd, data + off, desc_size_);
      if (!valid_group(group, gd)) return kerr(KError::Inval);
    }
  }
  if (home == bitmap_block(0) + 2) {
    if (auto st = read_fs_blocks(home, 1, scratch2_); !st) return st;
    const size_t off = (EXT4_JOURNAL_INO - 1) * inode_size_;
    if (memcmp(data + off, scratch2_ + off, inode_size_))
      return kerr(KError::Inval);
    Ext4Inode root{};
    memcpy(&root, data + (EXT4_ROOT_INO - 1) * inode_size_, sizeof(root));
    const auto* eh = reinterpret_cast<const Ext4ExtentHeader*>(root.i_block);
    if ((root.i_mode & VFS_S_IFMT) != VFS_S_IFDIR ||
        root.i_flags != EXT4_EXTENTS_FL || root.i_size_high || !root.i_size_lo ||
        root.i_size_lo % block_size_ || root.i_size_lo / block_size_ > total_blocks_ ||
        !eh->eh_entries || !valid_extents(eh, true)) return kerr(KError::Inval);
  }
  return kok();
}
#endif

KStatus Ext4Fs::journal_replay() {
  if (!journal_ || journal_io_ == nullptr) {
    return kok();
  }
  if (auto st = journal_read(0, journal_io_); !st) {
    return st;
  }
  if (get_be32(journal_io_) != kJbd2Magic) {
    return kerr(KError::Inval);
  }
  uint32_t start = get_be32(journal_io_ + 0x1C);
  journal_seq_ = get_be32(journal_io_ + 0x18);
#ifdef DAVEOS_EXT4_SERVICE
  if (get_be32(journal_io_ + 4) != kJbd2SuperV2 ||
      get_be32(journal_io_ + 0x0C) != block_size_ ||
      get_be32(journal_io_ + 0x10) != journal_len_ ||
      get_be32(journal_io_ + 0x14) != 1 || start > 1 || !journal_seq_ ||
      get_be32(journal_io_ + 0x20) || get_be32(journal_io_ + 0x24) ||
      get_be32(journal_io_ + 0x28) || get_be32(journal_io_ + 0x2C))
    return kerr(KError::Inval);
#endif
  if (journal_seq_ == 0) {
    journal_seq_ = 1;
  }
  if (start == 0) {
    return kok();
  }

  printf("ext4: replaying journal from block %u\n", start);
  journal_replaying_ = true;
  uint32_t pos = start;
  uint32_t scanned = 0;
  uint32_t pending_home[k_txn_max];
  uint8_t* pending_data[k_txn_max];
  int pending_n = 0;
  uint32_t pending_seq = 0;
  bool in_txn = false;

  auto drop_pending = [&]() {
    for (int i = 0; i < pending_n; i++) {
      pending_data[i] = nullptr;
    }
    pending_n = 0;
    in_txn = false;
  };

  while (scanned < journal_len_) {
    if (auto st = journal_read(pos, scratch_); !st) {
      journal_replaying_ = false;
      return st;
    }
    if (get_be32(scratch_) != kJbd2Magic) {
      break;
    }
    uint32_t type = get_be32(scratch_ + 4);
    uint32_t seq = get_be32(scratch_ + 8);
#ifdef DAVEOS_EXT4_SERVICE
    /* A stale descriptor/commit or an incomplete transaction is not a
     * checkpoint. Never scan through to a previous transaction's tail. */
    if (seq != journal_seq_ ||
        type != (in_txn ? kJbd2Commit : kJbd2Descriptor)) break;
#endif
    if (type == kJbd2Descriptor) {
      drop_pending();
      in_txn = true;
      pending_seq = seq;
      uint32_t off = 12;
      while (off + 8 <= block_size_) {
        uint32_t home = get_be32(scratch_ + off);
        uint16_t flags = get_be16(scratch_ + off + 6);
#ifdef DAVEOS_EXT4_SERVICE
        if (pending_n >= static_cast<int>(k_txn_max) ||
            pos + 2 >= journal_len_ || home >= total_blocks_ ||
            (home >= journal_base_ && home - journal_base_ < journal_len_) ||
            get_be16(scratch_ + off + 4) || !(flags & kJbd2FlagSameUuid) ||
            (flags & ~(kJbd2FlagEscape | kJbd2FlagSameUuid | kJbd2FlagLastTag))) {
          journal_replaying_ = false;
          return kerr(KError::Inval);
        }
        for (int i = 0; i < pending_n; ++i) {
          if (pending_home[i] == home) {
            journal_replaying_ = false;
            return kerr(KError::Inval);
          }
        }
#endif
        pos = journal_next(pos);
        scanned++;
        if (pending_n >= static_cast<int>(k_txn_max)) {
          break;
        }
        if (txn_[pending_n].data == nullptr) {
          auto page = ext4_platform::allocate();
          if (!page) {
            journal_replaying_ = false;
            return kerr(KError::Nomem);
          }
          txn_[pending_n].data = static_cast<uint8_t*>(*page);
        }
        if (auto st = journal_read(pos, txn_[pending_n].data); !st) {
          journal_replaying_ = false;
          return st;
        }
        if ((flags & kJbd2FlagEscape) != 0) {
          put_be32(txn_[pending_n].data, kJbd2Magic);
        }
        pending_home[pending_n] = home;
        pending_data[pending_n] = txn_[pending_n].data;
        pending_n++;
        if ((flags & kJbd2FlagLastTag) != 0) {
          break;
        }
        off += 8;
      }
    } else if (type == kJbd2Commit && in_txn && seq == pending_seq) {
#ifdef DAVEOS_EXT4_SERVICE
      for (int i = 0; i < pending_n; ++i) {
        if (auto st = validate_replay(pending_home[i], pending_data[i]); !st) {
          journal_replaying_ = false;
          return st;
        }
      }
#endif
      for (int i = 0; i < pending_n; i++) {
        if (auto st = write_fs_blocks_home(pending_home[i], 1, pending_data[i]);
            !st) {
          journal_replaying_ = false;
          return st;
        }
#ifdef DAVEOS_EXT4_SERVICE
        if (pending_home[i] == 0) {
          memcpy(sb_, pending_data[i] + EXT4_SUPERBLOCK_OFFSET, sizeof(*sb_));
        }
#endif
      }
      drop_pending();
#ifdef DAVEOS_EXT4_SERVICE
      break;
#endif
    } else if (type == kJbd2SuperV2) {
      break;
    } else {
      break;
    }
    pos = journal_next(pos);
    scanned++;
    if (pos == start && scanned > 0) {
      break;
    }
  }

  journal_replaying_ = false;
#ifdef DAVEOS_EXT4_SERVICE
  if (auto st = dev_->flush(); !st) return st;
#endif
  if (auto st = journal_read(0, journal_io_); !st) {
    return st;
  }
  put_be32(journal_io_ + 0x1C, 0);
  if (++journal_seq_ == 0) journal_seq_ = 1;
  put_be32(journal_io_ + 0x18, journal_seq_);
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
#ifdef DAVEOS_EXT4_SERVICE
  if (auto st = dev_->flush(); !st) return st;
#endif
  printf("ext4: journal replay complete\n");
  return kok();
}

KStatus Ext4Fs::journal_open() {
  journal_close();
  if (sb_ == nullptr ||
      (sb_->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) == 0) {
    return kok();
  }
  if (sb_->s_journal_inum != EXT4_JOURNAL_INO) {
    return kerr(KError::Inval);
  }
  Ext4Inode in{};
  if (auto st = read_inode(EXT4_JOURNAL_INO, &in); !st) {
    return st;
  }
  uint64_t bytes = inode_size_bytes(in);
  if (bytes < block_size_ * 4 || bytes > block_size_ * 2048) {
    return kerr(KError::Inval);
  }
  journal_len_ = static_cast<uint32_t>(bytes / block_size_);
#ifdef DAVEOS_EXT4_SERVICE
  /* mkext4 reserves one contiguous run immediately after the root block.
   * read_inode already checked the extent header and physical bounds. */
  const auto* eh = reinterpret_cast<const Ext4ExtentHeader*>(in.i_block);
  const auto* ext = reinterpret_cast<const Ext4Extent*>(eh + 1);
  if ((in.i_mode & VFS_S_IFMT) != VFS_S_IFREG || in.i_links_count != 1 ||
      bytes % block_size_ || journal_len_ < 32 || journal_len_ > 2048 ||
      in.i_blocks_lo != journal_len_ * sectors_per_block_ || in.i_blocks_high ||
      eh->eh_depth || eh->eh_entries != 1 || ext->ee_block != 0 ||
      ext->ee_len != journal_len_ ||
      ext->ee_start_lo != bitmap_block(0) + 3 + sb_->s_inodes_per_group / 16) {
    return kerr(KError::Inval);
  }
  journal_base_ = ext->ee_start_lo;
  /* Recheck root with the now-reserved journal range excluded. */
  Ext4Inode root{};
  if (auto st = read_inode(EXT4_ROOT_INO, &root); !st) return st;
  ExtentRun run{};
  if (auto st = extent_lookup(root, 0, 1, &run); !st) return st;
  if (run.phys_block != journal_base_ - 1) return kerr(KError::Inval);
#endif
  auto io = ext4_platform::allocate();
  if (!io) {
    return kerr(KError::Nomem);
  }
  journal_io_ = static_cast<uint8_t*>(*io);
  journal_ = true;
  if (auto st = journal_read(0, journal_io_); !st) {
    journal_close();
    return st;
  }
  if (get_be32(journal_io_) != kJbd2Magic) {
    journal_close();
    return kerr(KError::Inval);
  }
  journal_seq_ = get_be32(journal_io_ + 0x18);
  if (journal_seq_ == 0) {
    journal_seq_ = 1;
  }
  printf("ext4: journal inode %u, %u blocks\n", EXT4_JOURNAL_INO, journal_len_);
  return journal_replay();
}

void Ext4Fs::journal_close() {
  if (txn_open_ && journal_) {
    txn_depth_ = 1;
    (void)journal_commit();
  }
  journal_ = false;
  journal_replaying_ = false;
  txn_open_ = false;
  txn_depth_ = 0;
  journal_len_ = 0;
#ifdef DAVEOS_EXT4_SERVICE
  journal_base_ = 0;
  io_error_ = KError::Ok;
#endif
  txn_n_ = 0;
  for (size_t i = 0; i < k_txn_max; i++) {
    if (txn_[i].data != nullptr) {
      ext4_platform::release(txn_[i].data);
      txn_[i].data = nullptr;
    }
    txn_[i].home = 0;
  }
  if (journal_io_ != nullptr) {
    ext4_platform::release(journal_io_);
    journal_io_ = nullptr;
  }
}

#ifndef DAVEOS_EXT4_SERVICE
KStatus Ext4Fs::journal_create() {
  uint32_t want = total_blocks_ / 64;
  if (want < 128) {
    want = 128;
  }
  if (want > 2048) {
    want = 2048;
  }
  if (want + 8 >= sb_->s_free_blocks_count_lo) {
    want = sb_->s_free_blocks_count_lo / 4;
  }
  if (want < 32) {
    return kerr(KError::Nomem);
  }

  Ext4Inode in{};
  memset(&in, 0, sizeof(in));
  in.i_mode = static_cast<uint16_t>(VFS_S_IFREG | 0600);
  in.i_links_count = 1;
  in.i_extra_isize = 32;
  init_empty_extents(&in);
  uint32_t sec = static_cast<uint32_t>(ext4_platform::now_ns() / 1000000000ull);
  in.i_atime = in.i_ctime = in.i_mtime = in.i_crtime = sec;

  for (uint32_t i = 0; i < want; i++) {
    auto blk = alloc_block(0);
    if (!blk) {
      return kerr(blk.error());
    }
    /* Build a single growing extent run when the allocator returns
     * consecutive blocks; otherwise append a new run. */
    auto* eh = reinterpret_cast<Ext4ExtentHeader*>(in.i_block);
    auto* ext = reinterpret_cast<Ext4Extent*>(eh + 1);
    if (eh->eh_depth != 0) {
      return kerr(KError::Inval);
    }
    if (eh->eh_entries > 0) {
      Ext4Extent& last = ext[eh->eh_entries - 1];
      uint64_t last_phys =
          (static_cast<uint64_t>(last.ee_start_hi) << 32) | last.ee_start_lo;
      if (last.ee_block + last.ee_len == i && last_phys + last.ee_len == *blk &&
          last.ee_len < 32768) {
        last.ee_len = static_cast<uint16_t>(last.ee_len + 1);
      } else if (eh->eh_entries < 4) {
        Ext4Extent& e = ext[eh->eh_entries];
        e.ee_block = i;
        e.ee_len = 1;
        e.ee_start_lo = *blk;
        e.ee_start_hi = 0;
        eh->eh_entries = static_cast<uint16_t>(eh->eh_entries + 1);
      } else {
        return kerr(KError::Nomem);
      }
    } else {
      ext[0].ee_block = 0;
      ext[0].ee_len = 1;
      ext[0].ee_start_lo = *blk;
      ext[0].ee_start_hi = 0;
      eh->eh_entries = 1;
    }
    in.i_blocks_lo += sectors_per_block_;
  }
  set_inode_size_bytes(&in, static_cast<uint64_t>(want) * block_size_);
  if (auto st = write_inode(EXT4_JOURNAL_INO, in); !st) {
    return st;
  }

  journal_len_ = want;
  auto io = ext4_platform::allocate();
  if (!io) {
    return kerr(KError::Nomem);
  }
  journal_io_ = static_cast<uint8_t*>(*io);
  journal_ = true;
  memset(journal_io_, 0, block_size_);
  put_be32(journal_io_, kJbd2Magic);
  put_be32(journal_io_ + 4, kJbd2SuperV2);
  put_be32(journal_io_ + 8, 1);
  put_be32(journal_io_ + 0x0C, block_size_);
  put_be32(journal_io_ + 0x10, want);
  put_be32(journal_io_ + 0x14, 1); /* s_first */
  put_be32(journal_io_ + 0x18, 1); /* s_sequence */
  put_be32(journal_io_ + 0x1C, 0); /* s_start */
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
  memset(scratch_, 0, block_size_);
  for (uint32_t i = 1; i < want; i++) {
    if (auto st = journal_write(i, scratch_); !st) {
      return st;
    }
  }

  sb_->s_feature_compat |= EXT4_FEATURE_COMPAT_HAS_JOURNAL;
  sb_->s_journal_inum = EXT4_JOURNAL_INO;
  journal_seq_ = 1;
  return flush_super();
}
#endif
