#include "cmdline.h"

#include "board.h"

#include <string.h>

namespace {

constexpr size_t kCmdlineMax = 512;
constexpr uint32_t kFdtMagic = 0xd00dfeedu;
constexpr uint32_t kFdtBeginNode = 0x1u;
constexpr uint32_t kFdtEndNode = 0x2u;
constexpr uint32_t kFdtProp = 0x3u;
constexpr uint32_t kFdtNop = 0x4u;
constexpr uint32_t kFdtEnd = 0x9u;

char g_cmdline[kCmdlineMax];

uint32_t be32(const void* p) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  return (static_cast<uint32_t>(b[0]) << 24) |
         (static_cast<uint32_t>(b[1]) << 16) |
         (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
}

size_t align4(size_t n) { return (n + 3u) & ~size_t{3}; }

const char* skip_ws(const char* p) {
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
    p++;
  }
  return p;
}

bool name_is_chosen(const char* name) {
  return strcmp(name, "chosen") == 0 || strncmp(name, "chosen@", 7) == 0;
}

/* Map firmware PA to a kernel VA usable after the higher-half jump. */
const uint8_t* dtb_bytes(uintptr_t dtb_pa) {
  if (dtb_pa == 0) {
    return nullptr;
  }
  /* Prefer high VA (TTBR1); fall back to identity VA while TTBR0 still maps. */
  const uint8_t* hi =
      reinterpret_cast<const uint8_t*>(phys_to_virt(dtb_pa));
  if (be32(hi) == kFdtMagic) {
    return hi;
  }
  const uint8_t* lo = reinterpret_cast<const uint8_t*>(dtb_pa);
  if (be32(lo) == kFdtMagic) {
    return lo;
  }
  return nullptr;
}

/* Copy bootargs string; returns false on parse failure / missing prop. */
bool fdt_copy_bootargs(uintptr_t dtb_pa) {
  const uint8_t* base = dtb_bytes(dtb_pa);
  if (base == nullptr) {
    return false;
  }
  uint32_t totalsize = be32(base + 4);
  uint32_t off_struct = be32(base + 8);
  uint32_t off_strings = be32(base + 12);
  if (totalsize < 40 || off_struct >= totalsize || off_strings >= totalsize) {
    return false;
  }

  const uint8_t* p = base + off_struct;
  const uint8_t* end = base + totalsize;
  const char* strings = reinterpret_cast<const char*>(base + off_strings);
  int depth = 0;
  int chosen_depth = -1;

  while (p + 4 <= end) {
    uint32_t token = be32(p);
    p += 4;
    if (token == kFdtNop) {
      continue;
    }
    if (token == kFdtEnd) {
      break;
    }
    if (token == kFdtBeginNode) {
      const char* name = reinterpret_cast<const char*>(p);
      size_t namelen = strlen(name) + 1;
      if (p + namelen > end) {
        return false;
      }
      p += align4(namelen);
      depth++;
      if (chosen_depth < 0 && name_is_chosen(name)) {
        chosen_depth = depth;
      }
      continue;
    }
    if (token == kFdtEndNode) {
      if (depth == chosen_depth) {
        chosen_depth = -1;
      }
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (token == kFdtProp) {
      if (p + 8 > end) {
        return false;
      }
      uint32_t len = be32(p);
      uint32_t nameoff = be32(p + 4);
      p += 8;
      if (p + len > end || off_strings + nameoff >= totalsize) {
        return false;
      }
      const char* pname = strings + nameoff;
      if (depth == chosen_depth && strcmp(pname, "bootargs") == 0) {
        size_t n = len;
        if (n > 0 && p[n - 1] == '\0') {
          n--;
        }
        if (n >= kCmdlineMax) {
          n = kCmdlineMax - 1;
        }
        memcpy(g_cmdline, p, n);
        g_cmdline[n] = '\0';
        return true;
      }
      p += align4(len);
      continue;
    }
    return false;
  }
  return false;
}

}  // namespace

namespace Cmdline {

void capture(uintptr_t dtb_pa) {
  g_cmdline[0] = '\0';
  uintptr_t pa = dtb_pa;
  if (pa == 0) {
    pa = BOARD_FDT_FALLBACK_PHYS;
  }
  (void)fdt_copy_bootargs(pa);
}

const char* raw() { return g_cmdline; }

bool has(const char* token) {
  if (token == nullptr || token[0] == '\0') {
    return false;
  }
  size_t tlen = strlen(token);
  const char* p = skip_ws(g_cmdline);
  while (*p != '\0') {
    const char* start = p;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
      p++;
    }
    size_t n = static_cast<size_t>(p - start);
    if (n == tlen && memcmp(start, token, tlen) == 0) {
      return true;
    }
    p = skip_ws(p);
  }
  return false;
}

const char* value(const char* key) {
  if (key == nullptr || key[0] == '\0') {
    return nullptr;
  }
  size_t klen = strlen(key);
  const char* p = skip_ws(g_cmdline);
  while (*p != '\0') {
    const char* start = p;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
      p++;
    }
    size_t n = static_cast<size_t>(p - start);
    if (n > klen && start[klen] == '=' && memcmp(start, key, klen) == 0) {
      /* Copy value only (not trailing cmdline) into a stable C string. */
      static char val_buf[kCmdlineMax];
      size_t vlen = n - klen - 1;
      if (vlen >= sizeof(val_buf)) {
        vlen = sizeof(val_buf) - 1;
      }
      memcpy(val_buf, start + klen + 1, vlen);
      val_buf[vlen] = '\0';
      return val_buf;
    }
    p = skip_ws(p);
  }
  return nullptr;
}

}  // namespace Cmdline

extern "C" void cmdline_capture(uintptr_t dtb_pa) { Cmdline::capture(dtb_pa); }
