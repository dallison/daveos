#include "ext4.h"

#include "pmm.h"
#include "timer.h"
#include "vfs.h"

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
  if (txn_n_ >= static_cast<int>(k_txn_max)) {
    int depth = txn_depth_;
    txn_depth_ = 1;
    if (auto st = journal_commit(); !st) {
      txn_depth_ = depth;
      return st;
    }
    txn_depth_ = depth;
    txn_open_ = true;
    txn_n_ = 0;
  }
  if (txn_[txn_n_].data == nullptr) {
    auto page = pmm.alloc();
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
  if (!journal_ || journal_replaying_) {
    return;
  }
  if (txn_depth_++ == 0) {
    txn_open_ = true;
    txn_n_ = 0;
  }
}

KStatus Ext4Fs::journal_commit() {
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

  /* Mark the journal dirty before writing the transaction so a crash
   * after the commit record still replays. The journal is rewritten from
   * logical block 1 on every commit; checkpoint then clears s_start. */
  if (auto st = journal_read(0, journal_io_); !st) {
    return st;
  }
  put_be32(journal_io_ + 0x14, 1); /* s_first */
  put_be32(journal_io_ + 0x18, journal_seq_);
  put_be32(journal_io_ + 0x1C, 1); /* s_start */
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
  if (auto st = dev_->flush(); !st) {
    return st;
  }

  /* One descriptor, the logged blocks, then a commit record. */
  memset(journal_io_, 0, block_size_);
  put_be32(journal_io_, kJbd2Magic);
  put_be32(journal_io_ + 4, kJbd2Descriptor);
  put_be32(journal_io_ + 8, journal_seq_);
  uint32_t tag_off = 12;
  uint32_t log = 1;
  if (auto st = journal_write(log, journal_io_); !st) {
    return st;
  }
  uint32_t desc_logical = log;
  log = journal_next(log);

  for (int i = 0; i < txn_n_; i++) {
    memcpy(scratch2_, txn_[i].data, block_size_);
    uint16_t flags = kJbd2FlagSameUuid;
    if (i + 1 == txn_n_) {
      flags = static_cast<uint16_t>(flags | kJbd2FlagLastTag);
    }
    if (get_be32(scratch2_) == kJbd2Magic) {
      memset(scratch2_, 0, 4);
      flags = static_cast<uint16_t>(flags | kJbd2FlagEscape);
    }
    if (auto st = journal_write(log, scratch2_); !st) {
      return st;
    }
    /* Tags live in the descriptor; rewrite it after each tag so a short
     * journal_io_ buffer is enough. */
    if (auto st = journal_read(desc_logical, journal_io_); !st) {
      return st;
    }
    put_be32(journal_io_ + tag_off, txn_[i].home);
    put_be16(journal_io_ + tag_off + 4, 0);
    put_be16(journal_io_ + tag_off + 6, flags);
    tag_off += 8;
    if (auto st = journal_write(desc_logical, journal_io_); !st) {
      return st;
    }
    log = journal_next(log);
  }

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
  journal_seq_++;
  put_be32(journal_io_ + 0x18, journal_seq_);
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
  txn_n_ = 0;
  journal_head_ = 1;
  return kok();
}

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
    if (type == kJbd2Descriptor) {
      drop_pending();
      in_txn = true;
      pending_seq = seq;
      uint32_t off = 12;
      while (off + 8 <= block_size_) {
        uint32_t home = get_be32(scratch_ + off);
        uint16_t flags = get_be16(scratch_ + off + 6);
        pos = journal_next(pos);
        scanned++;
        if (pending_n >= static_cast<int>(k_txn_max)) {
          break;
        }
        if (txn_[pending_n].data == nullptr) {
          auto page = pmm.alloc();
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
      for (int i = 0; i < pending_n; i++) {
        if (auto st = write_fs_blocks_home(pending_home[i], 1, pending_data[i]);
            !st) {
          journal_replaying_ = false;
          return st;
        }
      }
      drop_pending();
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
  if (auto st = journal_read(0, journal_io_); !st) {
    return st;
  }
  put_be32(journal_io_ + 0x1C, 0);
  journal_seq_++;
  put_be32(journal_io_ + 0x18, journal_seq_);
  if (auto st = journal_write(0, journal_io_); !st) {
    return st;
  }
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
  if (bytes < block_size_ * 4) {
    return kerr(KError::Inval);
  }
  journal_len_ = static_cast<uint32_t>(bytes / block_size_);
  auto io = pmm.alloc();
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
  txn_n_ = 0;
  for (size_t i = 0; i < k_txn_max; i++) {
    if (txn_[i].data != nullptr) {
      pmm.free(txn_[i].data);
      txn_[i].data = nullptr;
    }
    txn_[i].home = 0;
  }
  if (journal_io_ != nullptr) {
    pmm.free(journal_io_);
    journal_io_ = nullptr;
  }
}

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
  uint32_t sec = static_cast<uint32_t>(timer.realtime_ns() / 1000000000ull);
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
  auto io = pmm.alloc();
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
