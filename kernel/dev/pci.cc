#include "pci.h"

#include "cmdline.h"
#include "cpu.h"
#include "irqsave.h"
#include "safety.h"
#include "thread.h"
#include "timer.h"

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

#ifdef DAVEOS_BOARD_RPI4

constexpr uintptr_t kPcieBase = 0xfd500000u;
constexpr uintptr_t kMbox = 0xfe00b880u;

bool pcie_up = false;
uint64_t g_dma_offset = 0;

volatile uint8_t* pcie_base() {
  return reinterpret_cast<volatile uint8_t*>(phys_to_virt(kPcieBase));
}

uint32_t pcie_rd(uint32_t off) {
  return *reinterpret_cast<volatile uint32_t*>(pcie_base() + off);
}

void pcie_wr(uint32_t off, uint32_t value) {
  *reinterpret_cast<volatile uint32_t*>(pcie_base() + off) = value;
}

void wait_ns(uint64_t ns) {
  if (ns == 0) {
    return;
  }
  if (scheduler.started_flag() != 0 && ns >= 10000000ull) {
    uint32_t ticks = static_cast<uint32_t>((ns + 9999999ull) / 10000000ull);
    if (ticks == 0) {
      ticks = 1;
    }
    scheduler.delay(ticks);
    return;
  }
  uint64_t end = timer.monotonic_ns() + ns;
  while (timer.monotonic_ns() < end) {
  }
}

uint64_t round_up_pow2(uint64_t v) {
  if (v <= 0x10000ull) {
    return 0x10000ull;
  }
  uint64_t p = 1ull;
  while (p < v && p < (1ull << 35)) {
    p <<= 1;
  }
  return p;
}

/* SIZE field of an inbound window: log2(bytes) - 15 for 64 KiB and up. */
uint32_t encode_ibar(uint64_t size) {
  uint32_t log2 = 0;
  uint64_t s = size;
  while (s > 1) {
    s >>= 1;
    log2++;
  }
  if (log2 >= 16 && log2 <= 35) {
    return log2 - 15;
  }
  return 0;
}

/*
 * Bring up the BCM2711 root complex and the single downstream bus using the
 * firmware DTB's dma-ranges. VideoCore's NOTIFY_XHCI_RESET mailbox assumes
 * RC_BAR2 matches that DTB inbound window, and requires a fundamental reset
 * before reloading VL805 firmware on EEPROM-less Pi 4 boards.
 */
bool rpi_pcie_init() {
  if (pcie_up) {
    return true;
  }
  volatile uint8_t* base = pcie_base();

  uint64_t dma_pci = 0;
  uint64_t dma_cpu = 0;
  uint64_t dma_sz = BOARD_PCIE_DMA_WINDOW;
  Cmdline::PcieDmaRange r;
  if (Cmdline::pcie_dma_range(&r) && r.size != 0) {
    dma_pci = r.pci_addr;
    dma_cpu = r.cpu_addr;
    dma_sz = r.size;
  }
  uint64_t bar2_size = round_up_pow2(dma_sz);
  uint64_t dma_off = dma_pci - dma_cpu;
  g_dma_offset = dma_off;
  printf("pcie: dma-ranges pci=%#llx cpu=%#llx size=%#llx (bar2=%#llx off=%#llx)\n",
         static_cast<unsigned long long>(dma_pci),
         static_cast<unsigned long long>(dma_cpu),
         static_cast<unsigned long long>(dma_sz),
         static_cast<unsigned long long>(bar2_size),
         static_cast<unsigned long long>(dma_off));

  /*
   * The BCM2711 root complex raises an external abort on any access
   * outside the always-on reset block while the bridge is still in
   * reset. RGR1_SW_INIT_1 (0x9210) is the register that releases it, so
   * it has to be the first touch. Interrupt clear/mask below runs only
   * after that, once the 0x4300 block answers.
   */
  /* Assert bridge reset (bit 1) and PERST (bit 0) together. */
  uint32_t sw = pcie_rd(0x9210);
  pcie_wr(0x9210, sw | 0x3u);
  wait_ns(200000);
  /* Release bridge reset, wake SerDes, wait for SerDes to stabilize. */
  pcie_wr(0x9210, pcie_rd(0x9210) & ~0x2u);
  pcie_wr(0x4204, pcie_rd(0x4204) & ~0x08000000u);
  wait_ns(200000);

  /* SCB access, UR-as-all-ones config reads, 128-byte bursts, RCB modes. */
  uint32_t scb = encode_ibar(bar2_size);
  uint32_t misc = pcie_rd(0x4008);
  misc |= 0x1000u | 0x2000u | 0x400u | 0x80u;
  misc &= ~0x300000u;
  misc = (misc & ~0xf8000000u) | (scb << 27);
  pcie_wr(0x4008, misc);

  /* BAR1 and BAR3 off. BAR2 is the inbound DMA window from DTB dma-ranges. */
  pcie_wr(0x402c, 0);
  pcie_wr(0x4030, 0);
  pcie_wr(0x4034, (static_cast<uint32_t>(dma_off) & ~0x1fu) | scb);
  pcie_wr(0x4038, static_cast<uint32_t>(dma_off >> 32));
  pcie_wr(0x403c, 0);
  pcie_wr(0x4040, 0);

  /* Clear and mask interrupts again after bridge reset. */
  pcie_wr(0x4308, 0xffffffffu);
  (void)pcie_rd(0x4308);
  pcie_wr(0x4310, 0xffffffffu);
  (void)pcie_rd(0x4310);
  pcie_wr(0x4508, 0xffffffffu);
  pcie_wr(0x4510, 0xffffffffu);

  /* Deassert PERST and wait 100 ms per PCIe CEM spec. */
  pcie_wr(0x9210, pcie_rd(0x9210) & ~0x1u);
  wait_ns(100000000ull);

  bool link = false;
  for (int i = 0; i < 40; i++) {
    uint32_t st = pcie_rd(0x4068);
    if ((st & 0x20u) != 0 && (st & 0x10u) != 0) {
      link = true;
      break;
    }
    wait_ns(5000000ull);
  }
  if (!link) {
    printf("pcie: link down\n");
    return false;
  }
  if ((pcie_rd(0x4068) & 0x80u) == 0) {
    printf("pcie: not in root-complex mode\n");
    return false;
  }

  /* Outbound window after the link is up. */
  const uint64_t cpu = BOARD_PCIE_MMIO32_BASE_PHYS;
  const uint64_t pci = BOARD_PCIE_MMIO32_PCI_BASE;
  const uint64_t sz = BOARD_PCIE_MMIO32_SIZE;
  uint64_t phys_mb = cpu >> 20;
  uint64_t limit_mb = (cpu + sz - 1) >> 20;
  pcie_wr(0x400c, static_cast<uint32_t>(pci));
  pcie_wr(0x4010, static_cast<uint32_t>(pci >> 32));
  pcie_wr(0x4070, static_cast<uint32_t>(((phys_mb & 0xfff) << 4) |
                                       ((limit_mb & 0xfff) << 20)));
  pcie_wr(0x4080, static_cast<uint32_t>((phys_mb >> 12) & 0xff));
  pcie_wr(0x4084, static_cast<uint32_t>((limit_mb >> 12) & 0xff));

  /* Bridge class code, little-endian BAR2, no ASPM, CLKREQ enabled. */
  pcie_wr(0x043c, (pcie_rd(0x043c) & ~0x00ffffffu) | 0x060400u);
  pcie_wr(0x0188, pcie_rd(0x0188) & ~0xcu);
  pcie_wr(0x04dc, pcie_rd(0x04dc) & ~0xc00u);
  pcie_wr(0x4204, (pcie_rd(0x4204) & ~0x200000u) | 0x2u);

  uint16_t lnk =
      *reinterpret_cast<volatile uint16_t*>(base + 0xac + 0x12);
  printf("pcie: link up gen %u x%u bar2=%08x:%08x misc=%08x\n",
         static_cast<unsigned>(lnk & 0xf),
         static_cast<unsigned>((lnk >> 4) & 0x3f),
         pcie_rd(0x4038), pcie_rd(0x4034), pcie_rd(0x4008));

  /* Bus 0 = root port, bus 1 = VL805. Memory window matches outbound BAR. */
  *(base + 0x0c) = 16; /* 64-byte cache line size */
  pcie_wr(0x18, 0x00010100u);
  uint32_t mem_base = static_cast<uint32_t>((pci >> 16) & 0xfff0u);
  uint32_t mem_limit =
      static_cast<uint32_t>(((pci + sz - 1) >> 16) & 0xfff0u);
  pcie_wr(0x20, (mem_limit << 16) | mem_base);
  pcie_wr(0x24, 0x0000fff0u);
  pcie_wr(0x28, 0);
  pcie_wr(0x2c, 0);
  uint16_t cmd = *reinterpret_cast<volatile uint16_t*>(base + 0x04);
  *reinterpret_cast<volatile uint16_t*>(base + 0x04) =
      static_cast<uint16_t>(cmd | 0x146u);
  cpu_dma_barrier();

  pcie_up = true;
  return true;
}

volatile uint8_t* rpi_config_map(uint8_t bus, uint8_t dev, uint8_t fn,
                                 uint16_t off) {
  static uint32_t absent = 0xffffffffu;
  if (!pcie_up) {
    return reinterpret_cast<volatile uint8_t*>(&absent);
  }
  volatile uint8_t* base = pcie_base();
  if (bus == 0) {
    if (dev != 0 || fn != 0) {
      return reinterpret_cast<volatile uint8_t*>(&absent);
    }
    return base + off;
  }
  if (bus != 1 || dev != 0) {
    return reinterpret_cast<volatile uint8_t*>(&absent);
  }
  uint32_t idx = (static_cast<uint32_t>(bus) << 20) |
                 (static_cast<uint32_t>(dev) << 15) |
                 (static_cast<uint32_t>(fn) << 12);
  *reinterpret_cast<volatile uint32_t*>(base + 0x9000) = idx;
  cpu_dma_barrier();
  return base + 0x8000 + off;
}

alignas(64) uint32_t vl805_mbox[16];
bool vl805_mbox_burned = false;

bool vl805_mbox_exchange() {
  if (vl805_mbox_burned) {
    return false;
  }
  const uintptr_t va = reinterpret_cast<uintptr_t>(vl805_mbox);
  const uintptr_t pa = virt_to_phys(va);
  if ((pa & 63u) != 0 || pa >= 0x40000000u) {
    return false;
  }
  const uint32_t word = static_cast<uint32_t>(pa) | 0xc0000000u | 8u;
  auto* regs = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kMbox));
  const uint64_t end = timer.monotonic_ns() + 1000000000ull;
  cpu_dcache_clean_range(va, sizeof(vl805_mbox));
  cpu_dma_barrier();
  while ((regs[0x38 / 4] & 0x80000000u) != 0) {
    if (timer.monotonic_ns() > end) {
      vl805_mbox_burned = true;
      return false;
    }
  }
  regs[0x20 / 4] = word;
  cpu_dma_barrier();
  while (timer.monotonic_ns() < end) {
    if ((regs[0x18 / 4] & 0x40000000u) == 0 && regs[0] == word) {
      cpu_dma_barrier();
      cpu_dcache_invalidate_range(va, sizeof(vl805_mbox));
      cpu_dma_barrier();
      return true;
    }
  }
  vl805_mbox_burned = true;
  return false;
}

#endif  // DAVEOS_BOARD_RPI4

bool host_ready() {
#ifdef DAVEOS_BOARD_RPI4
  return rpi_pcie_init();
#else
  return BOARD_PCIE_ECAM_SIZE != 0;
#endif
}

}  // namespace

volatile uint8_t* Pci::config_addr(const Dev& d, uint16_t off) const {
#ifdef DAVEOS_BOARD_RPI4
  return rpi_config_map(d.bus, d.dev, d.fn, off);
#else
  uintptr_t pa = static_cast<uintptr_t>(BOARD_PCIE_ECAM_BASE_PHYS) +
                 (static_cast<uintptr_t>(d.bus) << 20) +
                 (static_cast<uintptr_t>(d.dev) << 15) +
                 (static_cast<uintptr_t>(d.fn) << 12) + off;
  return reinterpret_cast<volatile uint8_t*>(phys_to_virt(pa));
#endif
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
  if (!host_ready()) {
    return false;
  }
  for (uint32_t bus = 0; bus < 2; bus++) {
    for (uint32_t dv = 0; dv < 32; dv++) {
      for (uint32_t fn = 0; fn < 8; fn++) {
      Dev d;
      d.bus = static_cast<uint8_t>(bus);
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
  const uint64_t sz = (~mask) + 1;
  if ((lo_mask | hi_mask) == 0 || !sz || (sz & (sz - 1)) ||
      sz > BOARD_PCIE_MMIO32_SIZE) {
    write32(d, off, lo);
    if (is64) {
      write32(d, static_cast<uint16_t>(off + 4), hi);
    }
    return false;
  }
  uint64_t base = (static_cast<uint64_t>(hi) << 32) | (lo & ~0xfu);
  const uint64_t win = BOARD_PCIE_MMIO32_PCI_BASE;
  const uint64_t win_end = win + BOARD_PCIE_MMIO32_SIZE;
  if (base < win || base > win_end - sz || (base & (sz - 1))) {
    /* Unassigned, or left pointing outside the outbound window. */
    uint64_t at = align_up(mmio32_next_, sz);
    if (at < win) {
      at = align_up(win, sz);
    }
    if (at + sz > win_end) {
      write32(d, off, lo);
      if (is64) {
        write32(d, static_cast<uint16_t>(off + 4), hi);
      }
      return false;
    }
    mmio32_next_ = at + sz;
    base = at;
  } else if (base + sz > mmio32_next_) {
    mmio32_next_ = base + sz;
  }
  write32(d, off, static_cast<uint32_t>(base) | (lo & 0xfu));
  if (is64) {
    write32(d, static_cast<uint16_t>(off + 4), static_cast<uint32_t>(base >> 32));
  }
  if ((read32(d, off) & ~0xfu) != static_cast<uint32_t>(base) ||
      (is64 && read32(d, static_cast<uint16_t>(off + 4)) != (base >> 32)))
    return false;
  *phys = BOARD_PCIE_MMIO32_BASE_PHYS + (base - win);
  *size = sz;
  return true;
}

bool Pci::set_memory_only(const Dev& d, bool enable) const {
  constexpr uint16_t mask = kCmdMemory | kCmdBusMaster;
  const uint16_t bits = enable ? kCmdMemory : 0;
  write16(d, kCommand, (read16(d, kCommand) & ~mask) | bits);
  return (read16(d, kCommand) & mask) == bits;
}

bool Pci::enable_memory_and_bus_master(const Dev& d) const {
  const uint16_t cmd = read16(d, kCommand) & ~kCmdBusMaster;
  write16(d, kCommand, cmd);
  if ((read16(d, kCommand) & kCmdBusMaster) || !PciDma::attach(d.requester()))
    return false;
  constexpr uint16_t mask = kCmdMemory | kCmdBusMaster;
  write16(d, kCommand, cmd | mask);
  const uint16_t enabled = read16(d, kCommand);
  if (enabled != 0xffff && (enabled & mask) == mask) return true;
  (void)disable_bus_master(d);
  return false;
}

bool Pci::disable_bus_master(const Dev& d) const {
  write16(d, kCommand, read16(d, kCommand) & ~kCmdBusMaster);
  const bool disabled = !(read16(d, kCommand) & kCmdBusMaster);
  const bool detached = PciDma::detach(d.requester());
  return disabled && detached;
}

unsigned Pci::intx_irq(const Dev& d) const {
  if (d.irq_pin == 0 || d.irq_pin > 4) {
    return 0;
  }
#ifdef DAVEOS_BOARD_RPI4
  /* The one downstream port's INTA is wired to a single GIC SPI. */
  return BOARD_IRQ_PCI_BASE;
#else
  /* QEMU virt routes (device + pin-1) mod 4 to SPI 3..6. */
  unsigned spi_index = (static_cast<unsigned>(d.dev) + (d.irq_pin - 1u)) % 4u;
  return BOARD_IRQ_PCI_BASE + spi_index;
#endif
}

bool Pci::load_vl805_firmware(const Dev& d) const {
#ifdef DAVEOS_BOARD_RPI4
  if (d.vendor != 0x1106 || d.device != 0x3483) {
    return true;
  }
  /* Keep Memory and Bus Master off while VideoCore loads the VL805 firmware. */
  uint16_t cmd = read16(d, kCommand);
  write16(d, kCommand,
          static_cast<uint16_t>(cmd & ~(kCmdMemory | kCmdBusMaster)));
  *config_addr(d, 0x0c) = 16; /* 64-byte cache line size */

  uint32_t version = read32(d, 0x50);
  if (version != 0 && version != 0xffffffffu) {
    printf("pcie: VL805 firmware %08x (eeprom)\n", version);
    return true;
  }
  {
    IrqSave lock;
    const uint32_t dev_addr = (static_cast<uint32_t>(d.bus) << 20) |
                              (static_cast<uint32_t>(d.dev) << 15) |
                              (static_cast<uint32_t>(d.fn) << 12);
    vl805_mbox[0] = 28;
    vl805_mbox[1] = 0;
    vl805_mbox[2] = 0x00030058u; /* NOTIFY_XHCI_RESET */
    vl805_mbox[3] = 4;
    vl805_mbox[4] = 4;
    vl805_mbox[5] = dev_addr;
    vl805_mbox[6] = 0;
    if (!vl805_mbox_exchange() || vl805_mbox[1] != 0x80000000u ||
        (vl805_mbox[4] & 0x80000000u) == 0) {
      printf("pcie: VL805 firmware reload failed (status %08x %08x)\n",
             vl805_mbox[1], vl805_mbox[4]);
      return false;
    }
  }
  for (int i = 0; i < 50; i++) {
    wait_ns(2000000ull);
    version = read32(d, 0x50);
    if (version != 0 && version != 0xffffffffu) {
      break;
    }
  }
  printf("pcie: VL805 firmware %08x\n", version);
  return version != 0 && version != 0xffffffffu;
#else
  (void)d;
  return true;
#endif
}

uint64_t Pci::dma_offset() const {
#ifdef DAVEOS_BOARD_RPI4
  return g_dma_offset;
#else
  return 0;
#endif
}

size_t Pci::format_devices(char* buf, size_t buflen) const {
#if defined(DAVEOS_BOARD_RPI4) && DAVEOS_CONFIG_SERVICES && DAVEOS_CONFIG_USB_XHCI
  // /proc/pci must not start a second root-complex reset while the broker
  // sleeps during link training, nor bypass deferred startup or safety policy.
  if (!pcie_up) {
    if (buf && buflen) buf[0] = '\0';
    return 0;
  }
#endif
  if (buf == nullptr || buflen == 0 || !host_ready()) {
    if (buf != nullptr && buflen > 0) {
      buf[0] = '\0';
    }
    return 0;
  }
  size_t used = 0;
  for (uint32_t bus = 0; bus < 2; bus++) {
    for (uint32_t dv = 0; dv < 32; dv++) {
      for (uint32_t fn = 0; fn < 8; fn++) {
      Dev d;
      d.bus = static_cast<uint8_t>(bus);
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
  }
  buf[used] = '\0';
  return used;
}
