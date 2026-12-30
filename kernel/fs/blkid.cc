#include "blkid.h"

#include "blkopen.h"
#include "block.h"
#include "davefs.h"
#include "ext4.h"
#include "squashfs.h"
#include "kresult.h"
#include "thread.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace Blkid {
namespace {

struct Found {
  const char* type = nullptr;
  char uuid[37] = {};
  char label[17] = {};
};

void format_uuid(const uint8_t* u, char* out) {
  static constexpr char kHex[] = "0123456789abcdef";
  size_t o = 0;
  for (size_t i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[o++] = '-';
    }
    out[o++] = kHex[u[i] >> 4];
    out[o++] = kHex[u[i] & 0xf];
  }
  out[o] = '\0';
}

void copy_label(char* out, size_t out_len, const char* in, size_t in_len) {
  size_t n = 0;
  for (; n < in_len && n + 1 < out_len && in[n] != '\0'; n++) {
    unsigned char c = static_cast<unsigned char>(in[n]);
    out[n] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '?';
  }
  out[n] = '\0';
}

bool all_zero(const uint8_t* u, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (u[i] != 0) {
      return false;
    }
  }
  return true;
}

/* Recognize ext4 (with UUID and label), squashfs, or davefs (type only). */
bool probe(BlockDevice& dev, Found* out) {
  if (Ext4Fs::probe_super(dev)) {
    /* The ext4 superblock is 1024 bytes at byte offset 1024: sectors 2-3. */
    Ext4SuperBlock sb{};
    if (kfailed(dev.read_sectors(2, 2, &sb))) {
      return false;
    }
    out->type = "ext4";
    if (!all_zero(sb.s_uuid, sizeof(sb.s_uuid))) {
      format_uuid(sb.s_uuid, out->uuid);
    }
    copy_label(out->label, sizeof(out->label), sb.s_volume_name,
               sizeof(sb.s_volume_name));
    return true;
  }
#if DAVEOS_CONFIG_SQUASHFS
  if (SquashFs::probe_super(dev)) {
    out->type = "squashfs";
    return true;
  }
#endif
  if (dev.block_count() == 0) {
    return false;
  }
  uint8_t blk0[BLOCK_SIZE];
  if (kfailed(dev.read_sectors(0, 1, blk0))) {
    return false;
  }
  DaveFsSuper dfs{};
  memcpy(&dfs, blk0, sizeof(dfs));
  if (dfs.magic != DAVEFS_MAGIC) {
    return false;
  }
  out->type = "davefs";
  return true;
}

}  // namespace

size_t format_devices(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  PollWaitScope unwind;
  const size_t n = BlockNodes::entry_count();
  for (size_t i = 0; i < n; i++) {
    // A probe may wait on a removable disk. Pin only that entry and do
    // not cache pointers to the remaining devices across the wait.
    BlockNodes::Entry src{};
    if (!BlockNodes::entry_at(i, &src)) {
      continue;
    }
    Found f;
    if (!probe(*src.dev, &f) || (src.pin && src.pin->removed())) {
      continue;
    }
    char line[128];
    int len = snprintf(line, sizeof(line), "%s\t%s\t%s\t%s\n", src.name,
                       f.type, f.uuid, f.label);
    if (len < 0 || static_cast<size_t>(len) >= sizeof(line)) {
      continue;
    }
    if (used + static_cast<size_t>(len) >= buflen) {
      break;
    }
    memcpy(buf + used, line, static_cast<size_t>(len));
    used += static_cast<size_t>(len);
  }
  buf[used] = '\0';
  return used;
}

}  // namespace Blkid
