#include "pci.h"

#include <stdio.h>
#include <string.h>

Pci pci;

namespace {

constexpr uint16_t kVendorId = 0x00;
constexpr uint16_t kDeviceId = 0x02;
constexpr uint16_t kCommand = 0x04;
constexpr uint16_t kClassRev = 0x08;
constexpr uint16_t kHeaderType = 0x0e;
constexpr uint16_t kBar0 = 0x10;
constexpr uint16_t kIntPin = 0x3d;

constexpr uint16_t kCmdMemory = 0x2;
constexpr uint16_t kCmdBusMaster = 0x4;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

}  // namespace

volatile uint8_t* Pci::config_addr(const Dev& d, uint16_t off) const {
  uintptr_t pa = static_cast<uintptr_t>(BOARD_PCIE_ECAM_BASE_PHYS) +
                 (static_cast<uintptr_t>(d.bus) << 20) +
                 (static_cast<uintptr_t>(d.dev) << 15) +
                 (static_cast<uintptr_t>(d.fn) << 12) + off;
  return reinterpret_cast<volatile uint8_t*>(phys_to_virt(pa));
}

uint32_t Pci::read32(const Dev& d, uint16_t off) const {
  return *reinterpret_cast<volatile uint32_t*>(config_addr(d, off & ~3u));
}

uint16_t Pci::read16(const Dev& d, uint16_t off) const {
  return *reinterpret_cast<volatile uint16_t*>(config_addr(d, off & ~1u));
}

uint8_t Pci::read8(const Dev& d, uint16_t off) const {
  return *config_addr(d, off);
}

void Pci::write16(const Dev& d, uint16_t off, uint16_t value) const {
  *reinterpret_cast<volatile uint16_t*>(config_addr(d, off & ~1u)) = value;
}

void Pci::write32(const Dev& d, uint16_t off, uint32_t value) const {
  *reinterpret_cast<volatile uint32_t*>(config_addr(d, off & ~3u)) = value;
}

bool Pci::find_class(uint8_t cls, uint8_t sub, uint8_t prog_if, Dev* out) const {
  if (BOARD_PCIE_ECAM_SIZE == 0) {
    return false;
  }
  for (uint32_t dv = 0; dv < 32; dv++) {
    for (uint32_t fn = 0; fn < 8; fn++) {
      Dev d;
      d.dev = static_cast<uint8_t>(dv);
      d.fn = static_cast<uint8_t>(fn);
      d.vendor = read16(d, kVendorId);
      if (d.vendor == 0xffff) {
        if (fn == 0) {
          break; /* no device in this slot */
        }
        continue;
      }
      if (fn != 0 && (read8(d, kHeaderType) & 0x80) == 0) {
        break; /* single-function device: functions above 0 do not exist */
      }
      d.device = read16(d, kDeviceId);
      uint32_t rev = read32(d, kClassRev);
      d.prog_if = static_cast<uint8_t>(rev >> 8);
      d.sub = static_cast<uint8_t>(rev >> 16);
      d.cls = static_cast<uint8_t>(rev >> 24);
      d.irq_pin = read8(d, kIntPin);
      if (d.cls == cls && d.sub == sub && d.prog_if == prog_if) {
        *out = d;
        return true;
      }
    }
  }
  return false;
}

bool Pci::memory_bar(const Dev& d, unsigned index, uint64_t* phys,
                     uint64_t* size) {
  if (index > 5) {
    return false;
  }
  uint16_t off = static_cast<uint16_t>(kBar0 + 4 * index);
  uint32_t lo = read32(d, off);
  if ((lo & 1) != 0) {
    return false; /* I/O space BAR */
  }
  bool is64 = (lo & 0x6) == 0x4;
  uint32_t hi = is64 ? read32(d, static_cast<uint16_t>(off + 4)) : 0;

  /* Size: write all ones, read back the writable bits, restore. */
  write32(d, off, 0xffffffffu);
  uint32_t lo_mask = read32(d, off) & ~0xfu;
  uint32_t hi_mask = 0;
  if (is64) {
    write32(d, static_cast<uint16_t>(off + 4), 0xffffffffu);
    hi_mask = read32(d, static_cast<uint16_t>(off + 4));
  }
  /*
   * Address bits left writable. For a 64-bit BAR the upper half is writable
   * too, so hi_mask reads all ones for any size. A 32-bit BAR has no upper
   * half, so force those bits to one before taking ~mask.
   */
  uint64_t mask = is64 ? ((static_cast<uint64_t>(hi_mask) << 32) | lo_mask)
                       : (0xffffffff00000000ull | lo_mask);
  if ((lo_mask | hi_mask) == 0) {
    write32(d, off, lo);
    if (is64) {
      write32(d, static_cast<uint16_t>(off + 4), hi);
    }
    return false;
  }
  uint64_t sz = (~mask) + 1;
  uint64_t base = (static_cast<uint64_t>(hi) << 32) | (lo & ~0xfu);
  if (base == 0) {
    /* Unassigned: take the next aligned range from the 32-bit window. */
    uint64_t at = align_up(mmio32_next_, sz);
    if (at + sz > BOARD_PCIE_MMIO32_BASE_PHYS + BOARD_PCIE_MMIO32_SIZE) {
      write32(d, off, lo);
      if (is64) {
        write32(d, static_cast<uint16_t>(off + 4), hi);
      }
      return false;
    }
    mmio32_next_ = at + sz;
    base = at;
  }
  write32(d, off, static_cast<uint32_t>(base) | (lo & 0xfu));
  if (is64) {
    write32(d, static_cast<uint16_t>(off + 4), static_cast<uint32_t>(base >> 32));
  }
  *phys = base;
  *size = sz;
  return true;
}

void Pci::enable_memory_and_bus_master(const Dev& d) const {
  uint16_t cmd = read16(d, kCommand);
  write16(d, kCommand, static_cast<uint16_t>(cmd | kCmdMemory | kCmdBusMaster));
}

unsigned Pci::intx_irq(const Dev& d) const {
  if (d.irq_pin == 0 || d.irq_pin > 4) {
    return 0;
  }
  /* QEMU virt routes (device + pin-1) mod 4 to SPI 3..6. */
  unsigned spi_index = (static_cast<unsigned>(d.dev) + (d.irq_pin - 1u)) % 4u;
  return BOARD_IRQ_PCI_BASE + spi_index;
}

size_t Pci::format_devices(char* buf, size_t buflen) const {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  for (uint32_t dv = 0; dv < 32; dv++) {
    for (uint32_t fn = 0; fn < 8; fn++) {
      Dev d;
      d.dev = static_cast<uint8_t>(dv);
      d.fn = static_cast<uint8_t>(fn);
      d.vendor = read16(d, kVendorId);
      if (d.vendor == 0xffff) {
        if (fn == 0) {
          break; /* no device in this slot */
        }
        continue;
      }
      if (fn != 0 && (read8(d, kHeaderType) & 0x80) == 0) {
        break; /* single-function device: functions above 0 do not exist */
      }
      d.device = read16(d, kDeviceId);
      uint32_t rev = read32(d, kClassRev);
      d.prog_if = static_cast<uint8_t>(rev >> 8);
      d.sub = static_cast<uint8_t>(rev >> 16);
      d.cls = static_cast<uint8_t>(rev >> 24);
      d.irq_pin = read8(d, kIntPin);

      char line[160];
      int n = snprintf(line, sizeof(line),
                       "%02x:%02x.%x %04x %04x %02x %02x %02x %x %x",
                       static_cast<unsigned>(d.bus),
                       static_cast<unsigned>(d.dev),
                       static_cast<unsigned>(d.fn),
                       static_cast<unsigned>(d.vendor),
                       static_cast<unsigned>(d.device),
                       static_cast<unsigned>(d.cls),
                       static_cast<unsigned>(d.sub),
                       static_cast<unsigned>(d.prog_if),
                       static_cast<unsigned>(d.irq_pin), intx_irq(d));
      for (unsigned bar = 0; n > 0 && bar < 6; bar++) {
        int k = snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                         " %08x",
                         static_cast<unsigned>(read32(
                             d, static_cast<uint16_t>(kBar0 + 4 * bar))));
        n = k < 0 ? -1 : n + k;
      }
      if (n <= 0 || static_cast<size_t>(n) + 2 > sizeof(line)) {
        continue;
      }
      line[n++] = '\n';
      line[n] = '\0';
      if (used + static_cast<size_t>(n) >= buflen) {
        buf[used] = '\0';
        return used;
      }
      memcpy(buf + used, line, static_cast<size_t>(n));
      used += static_cast<size_t>(n);
    }
  }
  buf[used] = '\0';
  return used;
}
