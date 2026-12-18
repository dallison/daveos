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

/* /chosen/rng-seed from the launcher's DTB (host entropy when present). */
constexpr size_t kRngSeedMax = 64;
uint8_t g_rng_seed[kRngSeedMax];
size_t g_rng_seed_len = 0;
uint8_t g_mac[6];
bool g_ethernet;
Cmdline::PcieDmaRange g_pcie_dma;
bool g_has_pcie_dma;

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

/* Match /chosen by default, or a board-specific unit name. Callers must
 * copy the result before the firmware DTB is reclaimed. */
bool fdt_find_prop(uintptr_t dtb_pa, const char* want, const uint8_t** data,
                   size_t* len, const char* node = nullptr) {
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
  int match_depth = -1;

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
      if (match_depth < 0 && (node ? strcmp(name, node) == 0
                                   : depth == 2 && name_is_chosen(name))) {
        match_depth = depth;
      }
      continue;
    }
    if (token == kFdtEndNode) {
      if (depth == match_depth) {
        return false;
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
      uint32_t plen = be32(p);
      uint32_t nameoff = be32(p + 4);
      p += 8;
      if (p + plen > end || off_strings + nameoff >= totalsize) {
        return false;
      }
      const char* pname = strings + nameoff;
      if (depth == match_depth && strcmp(pname, want) == 0) {
        *data = p;
        *len = plen;
        return true;
      }
      p += align4(plen);
      continue;
    }
    return false;
  }
  return false;
}

/* Copy bootargs string; returns false on parse failure / missing prop. */
bool fdt_copy_bootargs(uintptr_t dtb_pa) {
  const uint8_t* data = nullptr;
  size_t n = 0;
  if (!fdt_find_prop(dtb_pa, "bootargs", &data, &n)) {
    return false;
  }
  if (n > 0 && data[n - 1] == '\0') {
    n--;
  }
  if (n >= kCmdlineMax) {
    n = kCmdlineMax - 1;
  }
  memcpy(g_cmdline, data, n);
  g_cmdline[n] = '\0';
  return true;
}

/* Optional host entropy; absent on DTBs built without --rng-seed-from-host. */
void fdt_copy_rng_seed(uintptr_t dtb_pa) {
  g_rng_seed_len = 0;
  const uint8_t* data = nullptr;
  size_t n = 0;
  if (!fdt_find_prop(dtb_pa, "rng-seed", &data, &n)) {
    return;
  }
  if (n > kRngSeedMax) {
    n = kRngSeedMax;
  }
  memcpy(g_rng_seed, data, n);
  g_rng_seed_len = n;
}

#ifdef BOARD_GENET_NODE
void fdt_copy_ethernet(uintptr_t pa) {
  const uint8_t* data = nullptr;
  size_t n = 0;
  g_ethernet = false;
  memset(g_mac, 0, sizeof(g_mac));
  if (!fdt_find_prop(pa, "reg", &data, &n, BOARD_GENET_NODE)) {
    return;
  }
  if (fdt_find_prop(pa, "status", &data, &n, BOARD_GENET_NODE) &&
      !(n == 5 && memcmp(data, "okay", 5) == 0) &&
      !(n == 3 && memcmp(data, "ok", 3) == 0)) {
    return;
  }
  g_ethernet = true;
  const char* keys[] = {"mac-address", "local-mac-address"};
  for (const char* key : keys) {
    if (fdt_find_prop(pa, key, &data, &n, BOARD_GENET_NODE) && n == 6 &&
        !(data[0] & 1) && memcmp(data, g_mac, 6) != 0) {
      memcpy(g_mac, data, 6);
      return;
    }
  }
}
#endif

#ifdef DAVEOS_BOARD_RPI4
void fdt_copy_pcie_dma_range(uintptr_t pa) {
  const uint8_t* data = nullptr;
  size_t n = 0;
  g_has_pcie_dma = false;
  g_pcie_dma = {};
  if (!fdt_find_prop(pa, "dma-ranges", &data, &n, "pcie@7d500000") || n < 28) {
    return;
  }
  /* 7 cells: [0]=pci_flags, [1..2]=pci_addr, [3..4]=cpu_addr, [5..6]=size. */
  g_pcie_dma.pci_addr =
      (static_cast<uint64_t>(be32(data + 4)) << 32) | be32(data + 8);
  g_pcie_dma.cpu_addr =
      (static_cast<uint64_t>(be32(data + 12)) << 32) | be32(data + 16);
  g_pcie_dma.size =
      (static_cast<uint64_t>(be32(data + 20)) << 32) | be32(data + 24);
  if (g_pcie_dma.size != 0) {
    g_has_pcie_dma = true;
  }
}
#endif

}  // namespace

namespace Cmdline {

void capture(uintptr_t dtb_pa) {
  g_cmdline[0] = '\0';
  uintptr_t pa = dtb_pa;
  if (pa == 0) {
    pa = BOARD_FDT_FALLBACK_PHYS;
  }
  (void)fdt_copy_bootargs(pa);
  fdt_copy_rng_seed(pa);
#ifdef BOARD_GENET_NODE
  fdt_copy_ethernet(pa);
#endif
#ifdef DAVEOS_BOARD_RPI4
  fdt_copy_pcie_dma_range(pa);
#endif
}

bool ethernet_mac(uint8_t out[6]) {
  memcpy(out, g_mac, 6);
  return g_ethernet;
}

bool pcie_dma_range(PcieDmaRange* out) {
  if (!g_has_pcie_dma || out == nullptr) {
    return false;
  }
  *out = g_pcie_dma;
  return true;
}

const char* raw() { return g_cmdline; }

const uint8_t* rng_seed(size_t* len) {
  *len = g_rng_seed_len;
  return g_rng_seed;
}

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
