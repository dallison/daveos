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
constexpr uintptr_t kPage = 4096u;

PhysMem::Region g_regions[PhysMem::kMaxRegions];
size_t g_region_count = 0;
uintptr_t g_base = BOARD_RAM_BASE_PHYS;
uintptr_t g_end = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;
size_t g_total_bytes = BOARD_RAM_SIZE;
PhysMem::Region g_dtb_range{0, 0};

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

uintptr_t page_up(uintptr_t addr) { return (addr + kPage - 1u) & ~(kPage - 1u); }

uintptr_t page_down(uintptr_t addr) { return addr & ~(kPage - 1u); }

const uint8_t* dtb_bytes(uintptr_t dtb_pa, uintptr_t* resolved_pa) {
  if (dtb_pa == 0) {
    dtb_pa = BOARD_FDT_FALLBACK_PHYS;
  }
  const uint8_t* hi = reinterpret_cast<const uint8_t*>(phys_to_virt(dtb_pa));
  if (be32(hi) == kFdtMagic) {
    if (resolved_pa != nullptr) {
      *resolved_pa = dtb_pa;
    }
    return hi;
  }
  return nullptr;
}

bool name_is_memory(const char* name) {
  return strcmp(name, "memory") == 0 || strncmp(name, "memory@", 7) == 0;
}

bool name_is_reserved_memory(const char* name) {
  return strcmp(name, "reserved-memory") == 0;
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

struct RegionList {
  PhysMem::Region items[PhysMem::kMaxRegions];
  size_t count = 0;

  void add(uintptr_t b, uintptr_t e) {
    const uintptr_t map_lo = BOARD_RAM_BASE_PHYS;
    const uintptr_t map_hi = BOARD_RAM_BASE_PHYS + BOARD_RAM_MAP_MAX;
    if (b < map_lo) {
      b = map_lo;
    }
    if (e > map_hi) {
      e = map_hi;
    }
    b = page_up(b);
    e = page_down(e);
    if (e <= b || count >= PhysMem::kMaxRegions) {
      return;
    }
    items[count++] = {b, e};
  }

  void normalize() {
    /* Insertion sort by base. */
    for (size_t i = 1; i < count; i++) {
      PhysMem::Region key = items[i];
      size_t j = i;
      while (j > 0 && items[j - 1].base > key.base) {
        items[j] = items[j - 1];
        j--;
      }
      items[j] = key;
    }
    /* Coalesce overlapping or adjacent regions. */
    size_t out = 0;
    for (size_t i = 0; i < count; i++) {
      if (out > 0 && items[i].base <= items[out - 1].end) {
        if (items[i].end > items[out - 1].end) {
          items[out - 1].end = items[i].end;
        }
      } else {
        items[out++] = items[i];
      }
    }
    count = out;
  }

  void subtract(uintptr_t hole_b, uintptr_t hole_e) {
    hole_b = page_down(hole_b);
    hole_e = page_up(hole_e);
    if (hole_e <= hole_b) {
      return;
    }
    size_t i = 0;
    while (i < count) {
      uintptr_t b = items[i].base;
      uintptr_t e = items[i].end;
      if (hole_e <= b || hole_b >= e) {
        i++;
        continue;
      }
      if (hole_b <= b && hole_e >= e) {
        for (size_t j = i + 1; j < count; j++) {
          items[j - 1] = items[j];
        }
        count--;
        continue;
      }
      if (hole_b <= b) {
        items[i].base = hole_e;
        i++;
        continue;
      }
      if (hole_e >= e) {
        items[i].end = hole_b;
        i++;
        continue;
      }
      /* Hole splits items[i] into [b, hole_b) and [hole_e, e). */
      items[i].end = hole_b;
      if (count < PhysMem::kMaxRegions) {
        for (size_t j = count; j > i + 1; j--) {
          items[j] = items[j - 1];
        }
        items[i + 1] = {hole_e, e};
        count++;
      }
      i += 2;
    }
  }
};

/* Parse all /memory nodes plus FDT memreserve and no-map /reserved-memory. */
bool fdt_ram_from_memory_nodes(uintptr_t dtb_pa, RegionList* out) {
  uintptr_t resolved_pa = 0;
  const uint8_t* base = dtb_bytes(dtb_pa, &resolved_pa);
  if (base == nullptr) {
    return false;
  }
  uint32_t totalsize = be32(base + 4);
  uint32_t off_struct = be32(base + 8);
  uint32_t off_strings = be32(base + 12);
  uint32_t off_rsvmap = be32(base + 16);
  if (totalsize < 40 || off_struct >= totalsize || off_strings >= totalsize) {
    return false;
  }
  g_dtb_range = {page_down(resolved_pa), page_up(resolved_pa + totalsize)};

  const uint8_t* p = base + off_struct;
  const uint8_t* end = base + totalsize;
  const char* strings = reinterpret_cast<const char*>(base + off_strings);

  uint32_t root_addr_cells = 2;
  uint32_t root_size_cells = 1;
  uint32_t rsv_addr_cells = 2;
  uint32_t rsv_size_cells = 1;
  int depth = 0;
  int mem_depth = -1;
  int rsv_depth = -1;

  /* Pending /reserved-memory child state: subtract only if it has no-map. */
  bool child_no_map = false;
  PhysMem::Region child_regs[8];
  size_t child_reg_count = 0;

  RegionList no_map_holes{};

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
      if (depth == 2 && mem_depth < 0 && name_is_memory(name)) {
        mem_depth = depth;
      } else if (depth == 2 && rsv_depth < 0 && name_is_reserved_memory(name)) {
        rsv_depth = depth;
        rsv_addr_cells = root_addr_cells;
        rsv_size_cells = root_size_cells;
      } else if (rsv_depth == 2 && depth == 3) {
        child_no_map = false;
        child_reg_count = 0;
      }
      continue;
    }
    if (token == kFdtEndNode) {
      if (rsv_depth == 2 && depth == 3) {
        if (child_no_map) {
          for (size_t i = 0; i < child_reg_count; i++) {
            no_map_holes.add(child_regs[i].base, child_regs[i].end);
          }
        }
        child_no_map = false;
        child_reg_count = 0;
      }
      if (depth == mem_depth) {
        mem_depth = -1;
      }
      if (depth == rsv_depth) {
        rsv_depth = -1;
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
      root_addr_cells = be32(p);
    } else if (depth == 1 && strcmp(pname, "#size-cells") == 0 && len == 4) {
      root_size_cells = be32(p);
    } else if (depth == rsv_depth && strcmp(pname, "#address-cells") == 0 &&
               len == 4) {
      rsv_addr_cells = be32(p);
    } else if (depth == rsv_depth && strcmp(pname, "#size-cells") == 0 &&
               len == 4) {
      rsv_size_cells = be32(p);
    } else if (depth == mem_depth && strcmp(pname, "reg") == 0) {
      size_t cells = static_cast<size_t>(root_addr_cells) + root_size_cells;
      size_t entry = cells * 4u;
      if (entry != 0 && (len % entry) == 0 && root_addr_cells >= 1 &&
          root_addr_cells <= 2 && root_size_cells >= 1 &&
          root_size_cells <= 2) {
        for (uint32_t off = 0; off + entry <= len;
             off += static_cast<uint32_t>(entry)) {
          const uint8_t* e = p + off;
          uint64_t apa = root_addr_cells == 1 ? be32(e) : be64(e);
          const uint8_t* sp = e + root_addr_cells * 4u;
          uint64_t asz = root_size_cells == 1 ? be32(sp) : be64(sp);
          if (asz == 0 || apa + asz < apa) {
            continue;
          }
          out->add(static_cast<uintptr_t>(apa),
                   static_cast<uintptr_t>(apa + asz));
        }
      }
    } else if (rsv_depth == 2 && depth == 3) {
      if (strcmp(pname, "no-map") == 0) {
        child_no_map = true;
      } else if (strcmp(pname, "reg") == 0) {
        size_t cells = static_cast<size_t>(rsv_addr_cells) + rsv_size_cells;
        size_t entry = cells * 4u;
        if (entry != 0 && (len % entry) == 0 && rsv_addr_cells >= 1 &&
            rsv_addr_cells <= 2 && rsv_size_cells >= 1 && rsv_size_cells <= 2) {
          for (uint32_t off = 0; off + entry <= len;
               off += static_cast<uint32_t>(entry)) {
            const uint8_t* e = p + off;
            uint64_t apa = rsv_addr_cells == 1 ? be32(e) : be64(e);
            const uint8_t* sp = e + rsv_addr_cells * 4u;
            uint64_t asz = rsv_size_cells == 1 ? be32(sp) : be64(sp);
            if (asz == 0 || apa + asz < apa || child_reg_count >= 8) {
              continue;
            }
            child_regs[child_reg_count++] = {static_cast<uintptr_t>(apa),
                                             static_cast<uintptr_t>(apa + asz)};
          }
        }
      }
    }
    p += align4(len);
  }

  out->normalize();
  if (out->count == 0) {
    return false;
  }

  /* Subtract FDT memreserve entries (e.g. spin-table / firmware carve-outs). */
  if (off_rsvmap >= 40 && off_rsvmap + 16 <= totalsize) {
    const uint8_t* rp = base + off_rsvmap;
    while (rp + 16 <= end) {
      uint64_t raddr = be64(rp);
      uint64_t rsize = be64(rp + 8);
      rp += 16;
      if (raddr == 0 && rsize == 0) {
        break;
      }
      if (rsize != 0 && raddr + rsize >= raddr) {
        /* Never carve out the kernel's own base window below 16 MiB here;
         * PMM already marks [ram_base, _end) as Kernel. */
        if (raddr + rsize > BOARD_RAM_BASE_PHYS + UINT64_C(0x01000000)) {
          out->subtract(static_cast<uintptr_t>(raddr),
                        static_cast<uintptr_t>(raddr + rsize));
        }
      }
    }
  }

  /* Subtract /reserved-memory no-map ranges. */
  for (size_t i = 0; i < no_map_holes.count; i++) {
    out->subtract(no_map_holes.items[i].base, no_map_holes.items[i].end);
  }

  return out->count > 0;
}

bool ram_from_cmdline(RegionList* out) {
  const char* mb = Cmdline::value("daveos.ram_mb");
  uint64_t n = 0;
  if (!parse_u64(mb, &n) || n == 0) {
    return false;
  }
  uint64_t bytes = n * (UINT64_C(1024) * 1024u);
  if (bytes < kPage || bytes > BOARD_RAM_MAP_MAX) {
    return false;
  }
  out->add(BOARD_RAM_BASE_PHYS,
           BOARD_RAM_BASE_PHYS + static_cast<uintptr_t>(bytes));
  return out->count > 0;
}

}  // namespace

namespace PhysMem {

void init(uintptr_t dtb_pa) {
  RegionList list{};
  g_dtb_range = {0, 0};

  if (!fdt_ram_from_memory_nodes(dtb_pa, &list)) {
    if (!ram_from_cmdline(&list)) {
      list.add(BOARD_RAM_BASE_PHYS, BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE);
    }
  }

#ifdef DAVEOS_BOARD_RPI4
  /* BCM2711 low-peripheral MMIO + GIC window (0xfc000000..0x100000000) is
   * mapped Device and must never be handed to PMM. */
  list.subtract(UINT64_C(0xfc000000), UINT64_C(0x100000000));
#endif

  list.normalize();
  if (list.count == 0) {
    list.add(BOARD_RAM_BASE_PHYS, BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE);
  }

  g_region_count = list.count;
  g_total_bytes = 0;
  for (size_t i = 0; i < g_region_count; i++) {
    g_regions[i] = list.items[i];
    g_total_bytes += static_cast<size_t>(g_regions[i].end - g_regions[i].base);
  }
  g_base = g_regions[0].base;
  g_end = g_regions[g_region_count - 1].end;
}

size_t region_count() { return g_region_count; }

Region region(size_t index) {
  if (index >= g_region_count) {
    return {0, 0};
  }
  return g_regions[index];
}

Region dtb_phys_range() { return g_dtb_range; }

uintptr_t base_phys() { return g_base; }
uintptr_t end_phys() { return g_end; }
size_t size_bytes() { return g_total_bytes; }

bool contains_phys(uintptr_t pa) {
  for (size_t i = 0; i < g_region_count; i++) {
    if (pa >= g_regions[i].base && pa < g_regions[i].end) {
      return true;
    }
  }
  return false;
}

bool contains_phys_range(uintptr_t pa, size_t len) {
  if (len == 0) {
    return contains_phys(pa);
  }
  for (size_t i = 0; i < g_region_count; i++) {
    if (pa >= g_regions[i].base && pa < g_regions[i].end &&
        len <= static_cast<size_t>(g_regions[i].end - pa)) {
      return true;
    }
  }
  return false;
}

bool contains_virt(uintptr_t va) {
  if (va < BOARD_RAM_BASE) {
    return false;
  }
  return contains_phys(virt_to_phys(va));
}

}  // namespace PhysMem
