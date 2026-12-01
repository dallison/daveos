#include "physmem.h"

#include "board.h"
#include "cmdline.h"

#include <string.h>

namespace {

constexpr uint32_t kFdtMagic = 0xd00dfeedu;
constexpr uint32_t kFdtBeginNode = 0x1u;
constexpr uint32_t kFdtEndNode = 0x2u;
constexpr uint32_t kFdtProp = 0x3u;
constexpr uint32_t kFdtNop = 0x4u;
constexpr uint32_t kFdtEnd = 0x9u;

uintptr_t g_base = BOARD_RAM_BASE_PHYS;
uintptr_t g_end = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;

uint32_t be32(const void* p) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  return (static_cast<uint32_t>(b[0]) << 24) |
         (static_cast<uint32_t>(b[1]) << 16) |
         (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
}

uint64_t be64(const void* p) {
  return (static_cast<uint64_t>(be32(p)) << 32) |
         static_cast<uint64_t>(be32(static_cast<const uint8_t*>(p) + 4));
}

size_t align4(size_t n) { return (n + 3u) & ~size_t{3}; }

const uint8_t* dtb_bytes(uintptr_t dtb_pa) {
  if (dtb_pa == 0) {
    dtb_pa = BOARD_FDT_FALLBACK_PHYS;
  }
  const uint8_t* hi =
      reinterpret_cast<const uint8_t*>(phys_to_virt(dtb_pa));
  if (be32(hi) == kFdtMagic) {
    return hi;
  }
  return nullptr;
}

bool name_is_memory(const char* name) {
  return strcmp(name, "memory") == 0 || strncmp(name, "memory@", 7) == 0;
}

bool parse_u64(const char* s, uint64_t* out) {
  if (s == nullptr || *s < '0' || *s > '9') {
    return false;
  }
  uint64_t v = 0;
  while (*s >= '0' && *s <= '9') {
    v = v * 10u + static_cast<uint64_t>(*s - '0');
    s++;
  }
  if (*s != '\0') {
    return false;
  }
  *out = v;
  return true;
}

/* Best contiguous bank starting at BOARD_RAM_BASE_PHYS (qemu-virt / typical). */
bool fdt_ram_from_memory_nodes(uintptr_t dtb_pa, uintptr_t* base_out,
                               uintptr_t* end_out) {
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

  uint32_t addr_cells = 2;
  uint32_t size_cells = 1;
  int depth = 0;
  int mem_depth = -1;
  uintptr_t best_base = 0;
  uintptr_t best_end = 0;
  bool found = false;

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
      if (mem_depth < 0 && name_is_memory(name)) {
        mem_depth = depth;
      }
      continue;
    }
    if (token == kFdtEndNode) {
      if (depth == mem_depth) {
        mem_depth = -1;
      }
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (token != kFdtProp) {
      return false;
    }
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
    if (depth == 1 && strcmp(pname, "#address-cells") == 0 && len == 4) {
      addr_cells = be32(p);
    } else if (depth == 1 && strcmp(pname, "#size-cells") == 0 && len == 4) {
      size_cells = be32(p);
    } else if (depth == mem_depth && strcmp(pname, "reg") == 0) {
      size_t cells = static_cast<size_t>(addr_cells) + size_cells;
      size_t entry = cells * 4u;
      if (entry == 0 || (len % entry) != 0 || addr_cells == 0 ||
          addr_cells > 2 || size_cells == 0 || size_cells > 2) {
        p += align4(len);
        continue;
      }
      for (uint32_t off = 0; off + entry <= len; off += static_cast<uint32_t>(entry)) {
        const uint8_t* e = p + off;
        uint64_t apa = 0;
        uint64_t asz = 0;
        if (addr_cells == 1) {
          apa = be32(e);
        } else {
          apa = be64(e);
        }
        const uint8_t* sp = e + addr_cells * 4u;
        if (size_cells == 1) {
          asz = be32(sp);
        } else {
          asz = be64(sp);
        }
        if (asz == 0) {
          continue;
        }
        uintptr_t b = static_cast<uintptr_t>(apa);
        uintptr_t eaddr = b + static_cast<uintptr_t>(asz);
        if (b > eaddr) {
          continue; /* overflow */
        }
        /* Prefer the bank that covers the linked kernel load address. */
        if (b <= BOARD_RAM_BASE_PHYS && BOARD_RAM_BASE_PHYS < eaddr) {
          best_base = BOARD_RAM_BASE_PHYS;
          best_end = eaddr;
          found = true;
        } else if (!found && b == BOARD_RAM_BASE_PHYS) {
          best_base = b;
          best_end = eaddr;
          found = true;
        }
      }
    }
    p += align4(len);
  }

  if (!found) {
    return false;
  }
  *base_out = best_base;
  *end_out = best_end;
  return true;
}

bool ram_from_cmdline(uintptr_t* base_out, uintptr_t* end_out) {
  const char* mb = Cmdline::value("daveos.ram_mb");
  uint64_t n = 0;
  if (!parse_u64(mb, &n) || n == 0) {
    return false;
  }
  uint64_t bytes = n * (UINT64_C(1024) * 1024u);
  constexpr uint64_t kPage = 4096u;
  if (bytes < kPage || bytes > BOARD_RAM_MAP_MAX) {
    return false;
  }
  *base_out = BOARD_RAM_BASE_PHYS;
  *end_out = BOARD_RAM_BASE_PHYS + static_cast<uintptr_t>(bytes);
  return true;
}

void clamp_to_map(uintptr_t* base_out, uintptr_t* end_out) {
  uintptr_t map_end = BOARD_RAM_BASE_PHYS + BOARD_RAM_MAP_MAX;
  if (*base_out < BOARD_RAM_BASE_PHYS) {
    *base_out = BOARD_RAM_BASE_PHYS;
  }
  if (*end_out > map_end) {
    *end_out = map_end;
  }
  if (*end_out < *base_out + 4096u) {
    *base_out = BOARD_RAM_BASE_PHYS;
    *end_out = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;
  }
}

}  // namespace

namespace PhysMem {

void init(uintptr_t dtb_pa) {
  uintptr_t base = BOARD_RAM_BASE_PHYS;
  uintptr_t end = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;

  if (!fdt_ram_from_memory_nodes(dtb_pa, &base, &end)) {
    if (!ram_from_cmdline(&base, &end)) {
      base = BOARD_RAM_BASE_PHYS;
      end = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;
    }
  }
  clamp_to_map(&base, &end);
  g_base = base;
  g_end = end;
}

uintptr_t base_phys() { return g_base; }
uintptr_t end_phys() { return g_end; }
size_t size_bytes() { return static_cast<size_t>(g_end - g_base); }

bool contains_phys(uintptr_t pa) {
  return pa >= g_base && pa < g_end;
}

bool contains_virt(uintptr_t va) {
  if (va < BOARD_RAM_BASE) {
    return false;
  }
  return contains_phys(virt_to_phys(va));
}

}  // namespace PhysMem
