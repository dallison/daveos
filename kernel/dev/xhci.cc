/*
 * xHCI host controller driver: root-hub enumeration, EP0 control transfers,
 * one boot-protocol HID keyboard, and bulk endpoints for class drivers
 * (mass storage uses daveos_usb_* from a module or a service endpoint).
 *
 * Everything is polled from both the IRQ handler and thread context. The
 * event ring is drained under IrqSave. Bulk transfers are serialized with a
 * Mutex because they sleep. QEMU needs no IOMMU: DMA addresses are physical.
 */
#include "xhci.h"

#include "safety.h"

#include "board.h"
#include "cpu.h"
#include "input.h"
#include "input_abi.h"
#include "intc.h"
#include "irq_registry.h"
#include "irqsave.h"
#include "mutex.h"
#include "pci.h"
#include "pty.h"
#include "pmm.h"
#include "thread.h"
#include "timer.h"
#include "uart.h"
#include "usb_api.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace Xhci {
namespace {

/* Capability registers are at the start of BAR0. */
constexpr uint32_t kCapHcsParams1 = 0x04;
constexpr uint32_t kCapHcsParams2 = 0x08;
constexpr uint32_t kCapHccParams1 = 0x10;
constexpr uint32_t kCapDboff = 0x14;
constexpr uint32_t kCapRtsoff = 0x18;

/* Operational registers (offset from CAPLENGTH). */
constexpr uint32_t kOpUsbCmd = 0x00;
constexpr uint32_t kOpUsbSts = 0x04;
constexpr uint32_t kOpCrcr = 0x18;
constexpr uint32_t kOpDcbaap = 0x30;
constexpr uint32_t kOpConfig = 0x38;
constexpr uint32_t kOpPorts = 0x400;
constexpr uint32_t kOpPortStride = 0x10;

constexpr uint32_t kCmdRun = 1u << 0;
constexpr uint32_t kCmdHcRst = 1u << 1;
constexpr uint32_t kCmdIntE = 1u << 2;
constexpr uint32_t kStsHch = 1u << 0;
constexpr uint32_t kStsRw1c = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 10);
constexpr uint32_t kStsCnr = 1u << 11;

/* PORTSC bits. */
constexpr uint32_t kPortCcs = 1u << 0;
constexpr uint32_t kPortPed = 1u << 1;
constexpr uint32_t kPortPr = 1u << 4;
constexpr uint32_t kPortPp = 1u << 9;
constexpr uint32_t kPortCsc = 1u << 17;
constexpr uint32_t kPortPrc = 1u << 21;
/* Change bits (write 1 to clear) and PED (writing 1 disables): not preserved. */
constexpr uint32_t kPortRw1cMask = 0x00fe0000u | kPortPed;
constexpr uint32_t kPortChangeBits = 0x00fe0000u;

/* Runtime interrupter 0 registers, at RTSOFF + 0x20. */
constexpr uint32_t kIr0 = 0x20;
constexpr uint32_t kIrIman = 0x00;
constexpr uint32_t kIrImod = 0x04;
constexpr uint32_t kIrErstSz = 0x08;
constexpr uint32_t kIrErstBa = 0x10;
constexpr uint32_t kIrErdp = 0x18;
constexpr uint64_t kErdpEhb = 1u << 3;

/* TRB types. */
constexpr uint32_t kTrbNormal = 1;
constexpr uint32_t kTrbSetup = 2;
constexpr uint32_t kTrbData = 3;
constexpr uint32_t kTrbStatus = 4;
constexpr uint32_t kTrbLink = 6;
constexpr uint32_t kTrbEnableSlot = 9;
constexpr uint32_t kTrbDisableSlot = 10;
constexpr uint32_t kTrbAddressDevice = 11;
constexpr uint32_t kTrbConfigureEndpoint = 12;
constexpr uint32_t kTrbEvaluateContext = 13;
constexpr uint32_t kTrbResetEndpoint = 14;
constexpr uint32_t kTrbSetTrDequeue = 16;
constexpr uint32_t kTrbTransferEvent = 32;
constexpr uint32_t kTrbCommandComplete = 33;
constexpr uint32_t kTrbPortStatusChange = 34;

constexpr uint32_t kTrbCycle = 1u << 0;
constexpr uint32_t kTrbLinkToggle = 1u << 1;
constexpr uint32_t kTrbChain = 1u << 4;
constexpr uint32_t kTrbIoc = 1u << 5;
constexpr uint32_t kTrbIdt = 1u << 6;
constexpr uint32_t kTrbDirIn = 1u << 16;

/* Completion codes. */
constexpr uint32_t kCcSuccess = 1;
constexpr uint32_t kCcStall = 6;
constexpr uint32_t kCcShortPacket = 13;

/* Endpoint types (xHCI Table 6-9). */
constexpr uint32_t kEpControl = 4;
constexpr uint32_t kEpBulkOut = 2;
constexpr uint32_t kEpInterruptIn = 7;
constexpr uint32_t kEpBulkIn = 6;

/* Port speed IDs. */
constexpr uint32_t kSpeedFull = 1;
constexpr uint32_t kSpeedLow = 2;
constexpr uint32_t kSpeedHigh = 3;
constexpr uint32_t kSpeedSuper = 4;

/* USB standard requests and descriptor types. */
constexpr uint8_t kReqGetStatus = 0;
constexpr uint8_t kReqClearFeature = 1;
constexpr uint8_t kReqSetFeature = 3;
constexpr uint8_t kReqGetDescriptor = 6;
constexpr uint8_t kReqSetConfiguration = 9;
constexpr uint8_t kReqSetIdle = 0x0a;
constexpr uint8_t kReqSetProtocol = 0x0b;
constexpr uint8_t kDescDevice = 1;
constexpr uint8_t kDescConfig = 2;
constexpr uint8_t kDescInterface = 4;
constexpr uint8_t kDescEndpoint = 5;
constexpr uint8_t kDescHub = 0x29;
constexpr uint8_t kClassHid = 3;
constexpr uint8_t kClassHub = 9;
constexpr uint8_t kHidSubclassBoot = 1;
constexpr uint8_t kHidProtocolKeyboard = 1;
constexpr uint8_t kHidProtocolMouse = 2;

/* USB 2.0 hub port feature selectors. */
constexpr uint16_t kHubFeatPortReset = 4;
constexpr uint16_t kHubFeatPortPower = 8;
constexpr uint16_t kHubFeatCPortConn = 16;
constexpr uint16_t kHubFeatCPortEnable = 17;
constexpr uint16_t kHubFeatCPortSuspend = 18;
constexpr uint16_t kHubFeatCPortOverCurrent = 19;
constexpr uint16_t kHubFeatCPortReset = 20;

constexpr unsigned kRingTrbs = 256; /* one 4 KiB page per ring */
constexpr uint64_t kTimeout = 1000ull * 1000 * 1000;
constexpr unsigned kMaxUsb = 16;
constexpr unsigned kMaxHubPorts = 8;
constexpr size_t kBounceBytes = 16 * 4096;

struct Trb {
  uint64_t param;
  uint32_t status;
  uint32_t control;
};
static_assert(sizeof(Trb) == 16);

/* Register access through a mapped window. */
uint32_t rd32(volatile uint8_t* base, uint32_t off) {
  return *reinterpret_cast<volatile uint32_t*>(base + off);
}

void wr32(volatile uint8_t* base, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t*>(base + off) = v;
}

void wr64(volatile uint8_t* base, uint32_t off, uint64_t v) {
  wr32(base, off, static_cast<uint32_t>(v));
  wr32(base, off + 4, static_cast<uint32_t>(v >> 32));
}

/* Context fields in DMA memory, written as volatile. */
void ctx32(uint8_t* base, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t*>(base + off) = v;
}

void ctx64(uint8_t* base, uint32_t off, uint64_t v) {
  *reinterpret_cast<volatile uint64_t*>(base + off) = v;
}

/* DMA buffers are cached. Clean after the CPU writes, invalidate before the
 * CPU reads. The clean must complete to the point of coherency before a
 * doorbell: an inner-shareable barrier is not enough for the Pi's PCIe
 * master, which otherwise reads the command ring before the TRB is in DRAM. */
void dma_clean(const void* p, size_t n) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~uintptr_t(63);
  uintptr_t e = reinterpret_cast<uintptr_t>(p) + n;
  for (; a < e; a += 64) {
    cpu_dcache_clean_va(a);
  }
  cpu_dma_barrier();
}

void dma_inval(const void* p, size_t n) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~uintptr_t(63);
  uintptr_t e = reinterpret_cast<uintptr_t>(p) + n;
  for (; a < e; a += 64) {
    cpu_dcache_invalidate_va(a);
  }
  cpu_dma_barrier();
}

/* Allocate one zeroed page for DMA; returns its kernel VA and PCIe DMA address. */
bool dma_page(uint8_t** va, uint64_t* pa) {
#ifdef DAVEOS_BOARD_RPI4
  /* Inbound PCIe window covers the low BOARD_PCIE_DMA_LIMIT bytes of RAM. */
  auto page = pmm.alloc_below(BOARD_PCIE_DMA_LIMIT, PageUse::Kernel);
#else
  auto page = pmm.alloc(PageUse::Kernel);
#endif
  if (!page) {
    return false;
  }
  *va = static_cast<uint8_t*>(*page);
  /* Flush zeroed lines to DRAM and drop them from cache so a later eviction
   * cannot overwrite controller-written DMA data (event ring, scratchpads). */
  dma_clean(*va, 4096);
  dma_inval(*va, 4096);
  *pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page)) + pci.dma_offset();
  return true;
}

/* Producer side of a command, transfer, or interrupt ring. */
struct Ring {
  Trb* trb = nullptr;
  uint64_t pa = 0;
  unsigned enq = 0;
  uint32_t cycle = 1;

  void init(uint8_t* page, uint64_t phys) {
    trb = reinterpret_cast<Trb*>(page);
    pa = phys;
    enq = 0;
    cycle = 1;
    memset(page, 0, 4096);
    dma_clean(page, 4096);
  }

  /* Write one TRB at the producer index; returns its physical address. */
  uint64_t push(uint64_t param, uint32_t status, uint32_t control) {
    uint64_t at = pa + uint64_t(enq) * 16;
    Trb* t = &trb[enq];
    t->param = param;
    t->status = status;
    cpu_memory_barrier();
    t->control = (control & ~kTrbCycle) | cycle;
    dma_clean(t, sizeof(*t));
    enq++;
    if (enq == kRingTrbs - 1) {
      /* Last slot is a link back to the start, with cycle toggle. */
      Trb* l = &trb[enq];
      l->param = pa;
      l->status = 0;
      cpu_memory_barrier();
      l->control = (kTrbLink << 10) | kTrbLinkToggle | cycle;
      dma_clean(l, sizeof(*l));
      enq = 0;
      cycle ^= 1;
    }
    return at;
  }
};

/* Consumer side of the event ring. */
struct EventRing {
  Trb* trb = nullptr;
  uint64_t pa = 0;
  unsigned deq = 0;
  uint32_t ccs = 1;
};

/* One enumerated device. Bulk endpoints are opened on demand by a class driver. */
struct UsbDev {
  bool used = false;
  unsigned port = 0;        /* root hub port (1..N) */
  uint32_t route = 0;       /* xHCI route string (0 for root device) */
  unsigned depth = 0;       /* 0 = root device, 1+ = behind hub */
  unsigned parent_slot = 0; /* 0 = root device, else parent hub slot */
  unsigned parent_port = 0; /* 0 = root device, else hub downstream port */
  unsigned tt_slot = 0;     /* TT hub slot for LS/FS behind HS hub */
  unsigned tt_port = 0;     /* TT port number for LS/FS behind HS hub */
  unsigned slot = 0;
  unsigned max_dci = 1;
  uint32_t speed = 0;
  uint16_t vid = 0;
  uint16_t pid = 0;
  uint8_t dev_class = 0;
  uint8_t* devctx = nullptr; /* hardware-written output context */
  uint64_t devctx_pa = 0;
  uint8_t* inctx = nullptr; /* input context for configure commands */
  uint64_t inctx_pa = 0;
  Ring ep0;
  uint8_t* buf = nullptr; /* descriptor scratch */
  uint64_t buf_pa = 0;
  uint16_t cfg_len = 0;
  uint8_t cfg[1024] = {};

  bool is_hub = false;
  unsigned hub_ports = 0;
  uint8_t hub_fails[kMaxHubPorts] = {};
  Ring hub_ring;

  bool bulk_open = false;
  uint8_t ep_in_addr = 0;
  uint8_t ep_out_addr = 0;
  uint8_t dci_in = 0;
  uint8_t dci_out = 0;
  Ring bulk_in;
  Ring bulk_out;
};

struct Hc {
  bool running = false;
  volatile uint8_t* op = nullptr;
  volatile uint8_t* rt = nullptr;
  volatile uint8_t* db = nullptr;
  unsigned max_ports = 0;
  unsigned csz = 32; /* context size in bytes: 32 or 64 */
  unsigned irq = 0;

  Ring cmd;
  EventRing ev;
  uint64_t dcbaa_pa = 0;
  uint64_t* dcbaa = nullptr;

  /* Port being reset: its change bits belong to enumerate_port(). */
  unsigned resetting_port = 0;

  /* The last command completion, set by drain(). */
  bool cmd_done = false;
  uint64_t cmd_ptr = 0;
  uint32_t cmd_code = 0;
  uint32_t cmd_slot = 0;

  /* The last control or bulk transfer completion. */
  bool xfer_done = false;
  uint32_t xfer_wait_slot = 0;
  uint32_t xfer_wait_dci = 0;
  uint64_t xfer_ptr = 0;
  uint32_t xfer_code = 0;
  uint32_t xfer_residual = 0;

  /* Keyboard interrupt endpoint and its reports. */
  bool kb_ready = false;
  bool kb_halted = false;
  uint32_t kb_err_code = 0;
  unsigned kb_slot = 0;
  unsigned kb_dci = 0;
  Ring kb_ring;
  uint8_t* kb_reports = nullptr;
  uint64_t kb_reports_pa = 0;
  uint8_t kb_prev[6] = {};
  uint8_t kb_prev_mods = 0;
  /* Software autorepeat: HID SetIdle(0) only reports on change, so a held
   * key never reappears in process_report. poll_thread ticks this instead. */
  uint8_t kb_repeat_usage = 0;
  uint8_t kb_repeat_mods = 0;
  uint64_t kb_down_ns = 0;
  uint64_t kb_last_emit_ns = 0;
  bool kb_repeating = false;

  /* HID pointer: boot mouse (relative) or QEMU usb-tablet (absolute). */
  bool ms_ready = false;
  bool ms_halted = false;
  uint32_t ms_err_code = 0;
  bool ms_absolute = false; /* true → tablet report layout */
  unsigned ms_slot = 0;
  unsigned ms_dci = 0;
  unsigned ms_rep_len = 8;
  Ring ms_ring;
  uint8_t* ms_reports = nullptr;
  uint64_t ms_reports_pa = 0;
  uint8_t ms_buttons = 0;
  int32_t ms_abs_x = -1;
  int32_t ms_abs_y = -1;
};

/* Keep far fewer than kRingTrbs - 1 TRBs in flight on HID rings so the
 * producer never overwrites the Link TRB's cycle bit before the controller
 * crosses it on ring wrap. Give each in-flight report its own 64-byte cache
 * line (64 slots × 64 B = 4096 B) for non-coherent DMA on Pi 4. */
constexpr unsigned kHidInFlight = 16;
constexpr unsigned kHidReportStride = 64;
constexpr unsigned kHidReportMask = 63;

inline size_t hid_report_off(uint64_t idx) {
  return static_cast<size_t>(idx & kHidReportMask) * kHidReportStride;
}

Hc hc;
UsbDev g_usb[kMaxUsb];
unsigned g_nusb = 0;

/* Physically contiguous bounce buffer for bulk data. */
uint8_t* g_bounce = nullptr;
uint64_t g_bounce_pa = 0;

/* Serializes bulk transfers. Sleeps, so it's not for IRQ context. */
Mutex g_bulk_lock;
/* The single mass-storage claim is shared by both frontends. A recycled USB
 * slot must not silently redirect an existing handle to another device. */
int g_storage_slot = -1;
int g_storage_handle = -1;
uint32_t g_next_handle = 0;

void drain();

/* Poll until pred() holds or the timeout passes. Drains events on each pass. */
template <class Pred>
bool wait_for(Pred pred, uint64_t timeout_ns) {
  uint64_t end = timer.monotonic_ns() + timeout_ns;
  for (;;) {
    drain();
    if (pred()) {
      return true;
    }
    if (timer.monotonic_ns() > end) {
      return false;
    }
    /* Once the scheduler is up, a timed-out command must not spin the
     * CPU ahead of init. */
    if (scheduler.started_flag() != 0) {
      scheduler.delay(1);
    }
  }
}

volatile uint8_t* port_reg(unsigned port) {
  return hc.op + kOpPorts + (port - 1) * kOpPortStride;
}

/* Write PORTSC keeping the current bits and setting |bits|. */
void port_set(unsigned port, uint32_t bits) {
  volatile uint8_t* r = port_reg(port);
  uint32_t cur = rd32(r, 0);
  wr32(r, 0, (cur & ~kPortRw1cMask) | bits);
}

/* Clear the change bits for |port| (write 1 to clear). */
void port_clear_changes(unsigned port) {
  volatile uint8_t* r = port_reg(port);
  uint32_t cur = rd32(r, 0);
  wr32(r, 0, (cur & ~kPortRw1cMask) | (cur & kPortChangeBits));
}

void sleep_ms(uint32_t ms) {
  if (ms == 0) {
    return;
  }
  if (scheduler.started_flag() != 0) {
    uint32_t ticks = (ms + 9u) / 10u;
    if (ticks == 0) {
      ticks = 1;
    }
    scheduler.delay(ticks);
    return;
  }
  uint64_t end = timer.monotonic_ns() + uint64_t(ms) * 1000000ull;
  while (timer.monotonic_ns() < end) {
    drain();
  }
}

void fill_slot_ctx(const UsbDev& d, unsigned max_dci, bool is_hub = false,
                   unsigned hub_ports = 0, unsigned ttt = 0) {
  uint32_t dw0 = (d.route & 0xfffffu) | (d.speed << 20) | (max_dci << 27);
  if (is_hub) {
    dw0 |= 1u << 26;
  }
  uint32_t dw1 = d.port << 16;
  if (is_hub) {
    dw1 |= (hub_ports & 0xffu) << 24;
  }
  uint32_t dw2 = (d.tt_slot & 0xffu) | ((d.tt_port & 0xffu) << 8);
  if (is_hub && d.speed == kSpeedHigh) {
    dw2 |= (ttt & 3u) << 16;
  }
  ctx32(d.inctx, hc.csz + 0, dw0);
  ctx32(d.inctx, hc.csz + 4, dw1);
  ctx32(d.inctx, hc.csz + 8, dw2);
}

/* Send one command TRB and wait for its completion. Returns the code (0 on timeout). */
uint32_t command(uint32_t type, uint64_t param, uint32_t extra_control,
                 uint32_t* slot) {
  hc.cmd_done = false;
  uint64_t at = hc.cmd.push(param, 0, (type << 10) | extra_control);
  wr32(hc.db, 0, 0);
  if (!wait_for([&] { return hc.cmd_done && hc.cmd_ptr == at; }, kTimeout)) {
    printf("xhci: command %u timed out (trb %#llx sts %#x cmd %#x)\n", type,
           static_cast<unsigned long long>(at), rd32(hc.op, kOpUsbSts),
           rd32(hc.op, kOpUsbCmd));
    return 0;
  }
  if (slot != nullptr) {
    *slot = hc.cmd_slot;
  }
  return hc.cmd_code;
}

/* A control transfer on |ep0|. |data_pa| is the physical address of |len| bytes. */
bool control(Ring& ep0, unsigned slot, uint8_t bm, uint8_t req, uint16_t value,
             uint16_t index, uint16_t len, uint64_t data_pa) {
  const bool in = (bm & 0x80) != 0;
  uint64_t setup = uint64_t(bm) | (uint64_t(req) << 8) |
                   (uint64_t(value) << 16) | (uint64_t(index) << 32) |
                   (uint64_t(len) << 48);
  uint32_t trt = len == 0 ? 0 : (in ? 3 : 2);
  {
    IrqSave lock;
    hc.xfer_done = false;
    hc.xfer_wait_slot = slot;
    hc.xfer_wait_dci = 1;
  }
  ep0.push(setup, 8, (kTrbSetup << 10) | kTrbIdt | (trt << 16));
  if (len != 0) {
    ep0.push(data_pa, len, (kTrbData << 10) | (in ? kTrbDirIn : 0));
  }
  /* Status goes the opposite way from the data stage. */
  bool status_in = !(len != 0 && in);
  uint64_t at = ep0.push(
      0, 0, (kTrbStatus << 10) | kTrbIoc | (status_in ? kTrbDirIn : 0));
  wr32(hc.db, 4 * slot, 1);
  if (!wait_for(
          [&] {
            return hc.xfer_done &&
                   (hc.xfer_ptr == at ||
                    (hc.xfer_code != kCcSuccess &&
                     hc.xfer_code != kCcShortPacket));
          },
          kTimeout)) {
    IrqSave lock;
    hc.xfer_wait_slot = 0;
    hc.xfer_wait_dci = 0;
    printf("xhci: control request %02x/%02x timed out\n", bm, req);
    return false;
  }
  uint32_t code = hc.xfer_code;
  {
    IrqSave lock;
    hc.xfer_wait_slot = 0;
    hc.xfer_wait_dci = 0;
  }
  return code == kCcSuccess || code == kCcShortPacket;
}

bool get_descriptor(Ring& ep0, unsigned slot, uint8_t type, uint8_t index,
                    uint16_t len, uint8_t* buf, uint64_t buf_pa) {
  if (!control(ep0, slot, 0x80, kReqGetDescriptor,
               static_cast<uint16_t>((type << 8) | index), 0, len, buf_pa)) {
    return false;
  }
  dma_inval(buf, len);
  return true;
}

/* Map a USB HID keyboard usage to the character it types. */
char usage_char(uint8_t u, bool shift) {
  if (u >= 0x04 && u <= 0x1d) {
    char c = static_cast<char>('a' + (u - 0x04));
    return shift ? static_cast<char>(c - 32) : c;
  }
  if (u >= 0x1e && u <= 0x27) {
    static constexpr char kPlain[] = "1234567890";
    static constexpr char kShift[] = "!@#$%^&*()";
    int i = u - 0x1e;
    return shift ? kShift[i] : kPlain[i];
  }
  switch (u) {
    case 0x28: return '\n';
    case 0x29: return '\x1b';
    case 0x2a: return '\x7f'; /* Backspace, as the shell expects */
    case 0x2b: return '\t';
    case 0x2c: return ' ';
    case 0x2d: return shift ? '_' : '-';
    case 0x2e: return shift ? '+' : '=';
    case 0x2f: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
  }
}

/* USB keyboard → /dev/input/event0 only. Do not also feed /dev/console:
 * that is for serial/telnet getty. davewm reads event0 and routes keys to
 * the focused window (and its pty). */
void emit_bytes(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  for (size_t i = 0; i < len; i++) {
    const auto byte = static_cast<uint8_t>(data[i]);
    /* ^C, ^\, and ^Z signal the focused pty here, in the keyboard
     * interrupt, so a scrolling terminal cannot hold them up. */
    if (pty_keyboard_signal(byte)) {
      continue;
    }
    Input::push(DAVEOS_EV_KEY, static_cast<uint16_t>(byte), 1);
  }
}

/* Physical HID usage with press (value 1) or release (value 0). Repeat
 * stays on the translated text path and does not emit extra HID downs. */
void emit_hid(uint8_t usage, bool pressed) {
  Input::push(DAVEOS_EV_KEY, DAVEOS_KEY_HID(usage), pressed ? 1 : 0);
}

/* xterm modifyOtherKeys: CSI 27 ; 6 ; <code> ~ with modifier 6 = Ctrl+Shift.
 * dave-terminal uses this for C, V, and X so those chords are not the
 * control characters the shell expects. */
void emit_modify_other_keys(char letter) {
  char seq[12];
  seq[0] = 0x1b;
  seq[1] = '[';
  seq[2] = '2';
  seq[3] = '7';
  seq[4] = ';';
  seq[5] = '6';
  seq[6] = ';';
  int code = static_cast<unsigned char>(letter);
  int n = 7;
  if (code >= 100) {
    seq[n++] = static_cast<char>('0' + code / 100);
    code %= 100;
  }
  seq[n++] = static_cast<char>('0' + code / 10);
  seq[n++] = static_cast<char>('0' + code % 10);
  seq[n++] = '~';
  emit_bytes(seq, static_cast<size_t>(n));
}

/* xterm font-size chords: CSI 27 ; modifier ; code ~. Modifier 2 is Shift,
 * 6 is Ctrl+Shift. 43 is keypad plus, 45 is minus, 61 is the main '=' key. */
void emit_font_chord(char modifier, int code) {
  char seq[12];
  seq[0] = 0x1b;
  seq[1] = '[';
  seq[2] = '2';
  seq[3] = '7';
  seq[4] = ';';
  seq[5] = modifier;
  seq[6] = ';';
  seq[7] = static_cast<char>('0' + code / 10);
  seq[8] = static_cast<char>('0' + code % 10);
  seq[9] = '~';
  emit_bytes(seq, 10);
}

/* xterm SS3: ESC O <final>. Used for F1–F4. */
void emit_ss3(char final) {
  char seq[3] = {0x1b, 'O', final};
  emit_bytes(seq, 3);
}

/* xterm CSI n ~ for Insert, Delete, Page, and F5–F12. */
void emit_csi_tilde(int n) {
  char seq[8];
  seq[0] = 0x1b;
  seq[1] = '[';
  int len = 2;
  if (n >= 10) {
    seq[len++] = static_cast<char>('0' + n / 10);
  }
  seq[len++] = static_cast<char>('0' + n % 10);
  seq[len++] = '~';
  emit_bytes(seq, static_cast<size_t>(len));
}

void emit_key(uint8_t usage, uint8_t mods) {
  bool shift = (mods & 0x22) != 0;
  bool ctrl = (mods & 0x11) != 0;
  bool alt = (mods & 0x44) != 0;
  /* Arrow keys: ANSI cursor sequences that sh_edit understands. */
  switch (usage) {
    case 0x4f: emit_bytes("\x1b[C", 3); return;
    case 0x50: emit_bytes("\x1b[D", 3); return;
    case 0x51: emit_bytes("\x1b[B", 3); return;
    case 0x52: emit_bytes("\x1b[A", 3); return;
    case 0x49: emit_csi_tilde(2); return; /* Insert */
    case 0x4a: emit_bytes("\x1b[H", 3); return;
    case 0x4b: emit_csi_tilde(5); return; /* Page Up */
    case 0x4c: emit_csi_tilde(3); return; /* Delete */
    case 0x4d: emit_bytes("\x1b[F", 3); return;
    case 0x4e: emit_csi_tilde(6); return; /* Page Down */
    default: break;
  }
  /* Alt+F4 → ESC then 0x04 so davewm can close the focused window. */
  if (alt && !ctrl && usage == 0x3d) {
    char seq[2] = {0x1b, 0x04};
    emit_bytes(seq, 2);
    return;
  }
  /* F1–F12: xterm SS3 for F1–F4, CSI ~ for the rest. davewm still
   * opens a terminal on Ctrl+N / Ctrl+T. */
  if (usage >= 0x3a && usage <= 0x3d) {
    emit_ss3(static_cast<char>('P' + (usage - 0x3a)));
    return;
  }
  if (usage >= 0x3e && usage <= 0x45) {
    static constexpr int kFn[] = {15, 17, 18, 19, 20, 21, 23, 24};
    emit_csi_tilde(kFn[usage - 0x3e]);
    return;
  }
  /* Ctrl+Tab → ESC Tab so davewm can cycle (macOS steals Option/Cmd+Tab). */
  if (ctrl && !alt && usage == 0x2b) {
    char seq[2] = {0x1b, '\t'};
    emit_bytes(seq, 2);
    return;
  }
  /* Ctrl+N / Ctrl+T → ESC chord. */
  if (ctrl && !alt && (usage == 0x11 || usage == 0x17)) {
    char seq[2] = {0x1b, usage == 0x11 ? 'n' : 't'};
    emit_bytes(seq, 2);
    return;
  }
  /* xterm: Shift+KP_Add larger, Shift+KP_Subtract smaller, Ctrl+Shift+KP_Add
   * smaller. Ctrl+Shift+= and Ctrl+Shift+- are the same actions on a
   * keyboard that has no pad (Command+ is not a guest key). */
  if (!alt && usage == 0x57) {
    if (shift && ctrl) {
      emit_font_chord('6', 43);
    } else if (shift) {
      emit_font_chord('2', 43);
    } else {
      emit_bytes("+", 1);
    }
    return;
  }
  if (!alt && usage == 0x56) {
    if (shift) {
      emit_font_chord('2', 45);
    } else {
      emit_bytes("-", 1);
    }
    return;
  }
  if (!alt && ctrl && shift && usage == 0x2e) {
    emit_font_chord('6', 61);
    return;
  }
  if (!alt && ctrl && shift && usage == 0x2d) {
    emit_font_chord('6', 45);
    return;
  }
  /* Ctrl+Shift+C/V/X stay distinct from Ctrl+C/V/X. */
  if (ctrl && shift && !alt && usage >= 0x04 && usage <= 0x1d) {
    char letter = static_cast<char>('A' + (usage - 0x04));
    if (letter == 'C' || letter == 'V' || letter == 'X') {
      emit_modify_other_keys(letter);
      return;
    }
  }
  char c = usage_char(usage, shift);
  if (c == 0) {
    return;
  }
  if (ctrl && usage >= 0x04 && usage <= 0x1d) {
    /* Control-letter: 1 for A, 2 for B, ... */
    c = static_cast<char>(usage - 0x04 + 1);
  } else if (alt && !ctrl) {
    /* ESC-prefix for Alt/Option chords. */
    char esc = 0x1b;
    emit_bytes(&esc, 1);
  }
  emit_bytes(&c, 1);
}

/* Boot protocol report: [0]=modifiers, [1]=reserved, [2..7]=keycodes. */
void process_report(const uint8_t* r) {
  uint8_t mods = r[0];
  const uint64_t now = timer.monotonic_ns();
  uint8_t present[6] = {};
  int npresent = 0;
  for (int bit = 0; bit < 8; bit++) {
    const uint8_t mask = static_cast<uint8_t>(1u << bit);
    const bool was = (hc.kb_prev_mods & mask) != 0;
    const bool now_down = (mods & mask) != 0;
    if (was != now_down) {
      emit_hid(static_cast<uint8_t>(0xe0 + bit), now_down);
    }
  }
  hc.kb_prev_mods = mods;
  for (int i = 2; i < 8; i++) {
    uint8_t k = r[i];
    if (k < 4) {
      continue; /* 0 none, 1 rollover, 2 POST fail, 3 undefined */
    }
    if (npresent < 6) {
      present[npresent++] = k;
    }
    bool held = false;
    for (int j = 0; j < 6; j++) {
      if (hc.kb_prev[j] == k) {
        held = true;
        break;
      }
    }
    if (!held) {
      emit_hid(k, true);
      emit_key(k, mods);
      hc.kb_repeat_usage = k;
      hc.kb_repeat_mods = mods;
      hc.kb_down_ns = now;
      hc.kb_last_emit_ns = now;
      hc.kb_repeating = false;
    }
  }
  for (int j = 0; j < 6; j++) {
    const uint8_t k = hc.kb_prev[j];
    if (k < 4) {
      continue;
    }
    bool still = false;
    for (int i = 0; i < npresent; i++) {
      if (present[i] == k) {
        still = true;
        break;
      }
    }
    if (!still) {
      emit_hid(k, false);
    }
  }
  if (hc.kb_repeat_usage != 0) {
    bool still = false;
    for (int i = 0; i < npresent; i++) {
      if (present[i] == hc.kb_repeat_usage) {
        still = true;
        break;
      }
    }
    if (!still) {
      hc.kb_repeat_usage = 0;
    } else {
      hc.kb_repeat_mods = mods;
    }
  }
  if (npresent == 0) {
    hc.kb_repeat_usage = 0;
  }
  memcpy(hc.kb_prev, r + 2, 6);
}

/* ~400 ms delay, then ~25 Hz. Matches typical desktop defaults. */
constexpr uint64_t kKbRepeatDelayNs = 400ull * 1000 * 1000;
constexpr uint64_t kKbRepeatRateNs = 40ull * 1000 * 1000;

void keyboard_autorepeat_tick() {
  uint8_t usage = 0;
  uint8_t mods = 0;
  {
    IrqSave lock;
    if (!hc.kb_ready || hc.kb_repeat_usage == 0) {
      return;
    }
    bool still = false;
    for (int j = 0; j < 6; j++) {
      if (hc.kb_prev[j] == hc.kb_repeat_usage) {
        still = true;
        break;
      }
    }
    if (!still) {
      hc.kb_repeat_usage = 0;
      return;
    }
    const uint64_t now = timer.monotonic_ns();
    const uint64_t need = hc.kb_repeating ? kKbRepeatRateNs : kKbRepeatDelayNs;
    const uint64_t anchor =
        hc.kb_repeating ? hc.kb_last_emit_ns : hc.kb_down_ns;
    if (now - anchor < need) {
      return;
    }
    usage = hc.kb_repeat_usage;
    mods = hc.kb_repeat_mods;
    hc.kb_last_emit_ns = now;
    hc.kb_repeating = true;
  }
  emit_key(usage, mods);
}

/* A keyboard interrupt TRB finished: read its report and re-arm the buffer. */
void keyboard_complete(uint64_t trb_pa, uint32_t code, unsigned slot) {
  if (trb_pa < hc.kb_ring.pa || trb_pa >= hc.kb_ring.pa + 4096) {
    return;
  }
  uint64_t idx = (trb_pa - hc.kb_ring.pa) / 16;
  if (idx >= kRingTrbs - 1) {
    return;
  }
  if (code == kCcSuccess || code == kCcShortPacket) {
    uint8_t* rep = hc.kb_reports + hid_report_off(idx);
    dma_inval(rep, kHidReportStride);
    process_report(rep);
    /* The producer index is where the consumed buffer is re-armed. */
    unsigned enq = hc.kb_ring.enq;
    hc.kb_ring.push(hc.kb_reports_pa + hid_report_off(enq), 8,
                    (kTrbNormal << 10) | kTrbIoc);
    wr32(hc.db, 4 * slot, hc.kb_dci);
  } else {
    hc.kb_halted = true;
    hc.kb_err_code = code;
  }
}

void push_button_changes(uint8_t buttons) {
  uint8_t changed = buttons ^ hc.ms_buttons;
  if ((changed & 0x01) != 0) {
    Input::push(DAVEOS_EV_KEY, DAVEOS_BTN_LEFT, (buttons & 0x01) != 0 ? 1 : 0);
  }
  if ((changed & 0x02) != 0) {
    Input::push(DAVEOS_EV_KEY, DAVEOS_BTN_RIGHT, (buttons & 0x02) != 0 ? 1 : 0);
  }
  if ((changed & 0x04) != 0) {
    Input::push(DAVEOS_EV_KEY, DAVEOS_BTN_MIDDLE, (buttons & 0x04) != 0 ? 1 : 0);
  }
  hc.ms_buttons = buttons;
}

/* Relative mouse in report protocol. Boot protocol is only 3 bytes and has
 * no wheel; report protocol keeps buttons/dx/dy and adds wheel (and often a
 * report ID). |len| is the number of bytes the controller actually wrote. */
void process_mouse_report(const uint8_t* r, unsigned len) {
  if (len < 3) {
    return;
  }
  unsigned off = 0;
  /* Common HID layout: report ID 1, then boot-like payload. Only take that
   * path when there is room for buttons+dx+dy after the ID. Left-button
   * alone (r[0]==1) with a 3- or 4-byte boot-shaped report stays at off 0. */
  if (len >= 5 && r[0] == 1 && (r[1] & 0xf8) == 0) {
    off = 1;
  }
  if (len < off + 3) {
    return;
  }
  uint8_t buttons = r[off] & 0x07;
  int8_t dx = static_cast<int8_t>(r[off + 1]);
  int8_t dy = static_cast<int8_t>(r[off + 2]);
  int8_t wheel = 0;
  if (len >= off + 4) {
    wheel = static_cast<int8_t>(r[off + 3]);
  }
  uint8_t prev = hc.ms_buttons;
  push_button_changes(buttons);
  if (dx != 0) {
    Input::push(DAVEOS_EV_REL, DAVEOS_REL_X, dx);
  }
  if (dy != 0) {
    Input::push(DAVEOS_EV_REL, DAVEOS_REL_Y, dy);
  }
  if (wheel != 0) {
    Input::push(DAVEOS_EV_REL, DAVEOS_REL_WHEEL, wheel);
  }
  if (buttons != prev || dx != 0 || dy != 0 || wheel != 0) {
    Input::push_syn();
  }
}

/* QEMU usb-tablet: [0]=buttons, [1..2]=X LE, [3..4]=Y LE, [5]=wheel.
 * Axes are absolute 0..32767. */
void process_tablet_report(const uint8_t* r, unsigned len) {
  if (len < 5) {
    return;
  }
  uint8_t buttons = r[0] & 0x1f;
  int32_t x = static_cast<int32_t>(r[1] | (static_cast<uint16_t>(r[2]) << 8));
  int32_t y = static_cast<int32_t>(r[3] | (static_cast<uint16_t>(r[4]) << 8));
  int8_t wheel = 0;
  if (len >= 6) {
    wheel = static_cast<int8_t>(r[5]);
  }
  uint8_t prev = hc.ms_buttons;
  bool moved = false;
  push_button_changes(buttons);
  if (x != hc.ms_abs_x) {
    hc.ms_abs_x = x;
    Input::push(DAVEOS_EV_ABS, DAVEOS_ABS_X, x);
    moved = true;
  }
  if (y != hc.ms_abs_y) {
    hc.ms_abs_y = y;
    Input::push(DAVEOS_EV_ABS, DAVEOS_ABS_Y, y);
    moved = true;
  }
  if (wheel != 0) {
    Input::push(DAVEOS_EV_REL, DAVEOS_REL_WHEEL, wheel);
  }
  if (buttons != prev || moved || wheel != 0) {
    Input::push_syn();
  }
}

void mouse_complete(uint64_t trb_pa, uint32_t code, unsigned slot,
                    uint32_t remaining) {
  if (trb_pa < hc.ms_ring.pa || trb_pa >= hc.ms_ring.pa + 4096) {
    return;
  }
  uint64_t idx = (trb_pa - hc.ms_ring.pa) / 16;
  if (idx >= kRingTrbs - 1) {
    return;
  }
  if (code == kCcSuccess || code == kCcShortPacket) {
    uint8_t* rep = hc.ms_reports + hid_report_off(idx);
    dma_inval(rep, kHidReportStride);
    unsigned got = hc.ms_rep_len;
    if (remaining < got) {
      got -= remaining;
    }
    if (hc.ms_absolute) {
      process_tablet_report(rep, got);
    } else {
      process_mouse_report(rep, got);
    }
    unsigned enq = hc.ms_ring.enq;
    uint8_t* next = hc.ms_reports + hid_report_off(enq);
    memset(next, 0, kHidReportStride);
    dma_clean(next, kHidReportStride);
    hc.ms_ring.push(hc.ms_reports_pa + hid_report_off(enq), hc.ms_rep_len,
                    (kTrbNormal << 10) | kTrbIoc);
    wr32(hc.db, 4 * slot, hc.ms_dci);
  } else {
    hc.ms_halted = true;
    hc.ms_err_code = code;
  }
}

void handle_event(const Trb& e) {
  uint32_t type = (e.control >> 10) & 0x3f;
  uint32_t code = e.status >> 24;
  switch (type) {
    case kTrbCommandComplete:
      hc.cmd_done = true;
      hc.cmd_ptr = e.param;
      hc.cmd_code = code;
      hc.cmd_slot = e.control >> 24;
      break;
    case kTrbTransferEvent: {
      uint32_t slot = e.control >> 24;
      uint32_t ep = (e.control >> 16) & 0x1f;
      if (hc.kb_ready && slot == hc.kb_slot && ep == hc.kb_dci) {
        keyboard_complete(e.param, code, slot);
      } else if (hc.ms_ready && slot == hc.ms_slot && ep == hc.ms_dci) {
        mouse_complete(e.param, code, slot, e.status & 0xffffffu);
      } else if (hc.xfer_wait_slot != 0 && slot == hc.xfer_wait_slot &&
                 ep == hc.xfer_wait_dci) {
        hc.xfer_done = true;
        hc.xfer_ptr = e.param;
        hc.xfer_code = code;
        hc.xfer_residual = e.status & 0xffffffu;
      }
      break;
    }
    case kTrbPortStatusChange: {
      unsigned port = static_cast<unsigned>((e.param >> 24) & 0xff);
      if (port >= 1 && port <= hc.max_ports && port != hc.resetting_port) {
        port_clear_changes(port);
      }
      break;
    }
    default:
      break;
  }
}

/* Drain the event ring. Safe from IRQ context and from thread context. */
void drain() {
  if (!hc.running) {
    return;
  }
  IrqSave lock;
  for (;;) {
    volatile Trb* t = reinterpret_cast<volatile Trb*>(&hc.ev.trb[hc.ev.deq]);
    dma_inval(const_cast<Trb*>(&hc.ev.trb[hc.ev.deq]), sizeof(Trb));
    uint32_t ctl = t->control;
    if ((ctl & kTrbCycle) != hc.ev.ccs) {
      break;
    }
    Trb copy;
    copy.param = t->param;
    copy.status = t->status;
    copy.control = ctl;
    handle_event(copy);
    hc.ev.deq++;
    if (hc.ev.deq == kRingTrbs) {
      hc.ev.deq = 0;
      hc.ev.ccs ^= 1;
    }
  }
  wr64(hc.rt, kIr0 + kIrErdp,
       (hc.ev.pa + uint64_t(hc.ev.deq) * 16) | kErdpEhb);
}

void irq_handler(void*) {
  if (!hc.running) {
    return;
  }
  uint32_t sts = rd32(hc.op, kOpUsbSts);
  wr32(hc.op, kOpUsbSts, sts & kStsRw1c);
  uint32_t iman = rd32(hc.rt, kIr0 + kIrIman);
  wr32(hc.rt, kIr0 + kIrIman, iman | 1); /* write 1 to clear IP, keep IE */
  drain();
}

/* Reset the port, and return the speed ID if a device is enabled there. */
bool reset_port(unsigned port, uint32_t* speed) {
  uint32_t v = rd32(port_reg(port), 0);
  if ((v & kPortCcs) == 0) {
    return false;
  }
  printf("xhci: port %u: device connected\n", port);
  hc.resetting_port = port;
  port_set(port, kPortPr);
  bool done = wait_for(
      [&] { return (rd32(port_reg(port), 0) & kPortPrc) != 0; }, kTimeout);
  hc.resetting_port = 0;
  if (!done) {
    printf("xhci: port %u: reset timed out\n", port);
    return false;
  }
  port_clear_changes(port);
  v = rd32(port_reg(port), 0);
  if ((v & kPortPed) == 0) {
    printf("xhci: port %u: not enabled after reset\n", port);
    return false;
  }
  *speed = (v >> 10) & 0xf;
  return true;
}

uint32_t default_mps(uint32_t speed) {
  switch (speed) {
    case kSpeedSuper: return 512;
    case kSpeedHigh: return 64;
    default: return 8;
  }
}

/* Parsed from the configuration descriptor: the boot keyboard's interface and endpoint. */
struct KeyboardInfo {
  bool found = false;
  uint8_t config_value = 0;
  uint8_t iface = 0;
  uint8_t ep_addr = 0;
  uint16_t mps = 0;
  uint8_t interval = 0;
};

KeyboardInfo find_keyboard(const uint8_t* d, size_t total) {
  KeyboardInfo k;
  if (total >= 6) {
    k.config_value = d[5];
  }
  bool in_kbd = false;
  size_t i = 0;
  while (i + 2 <= total) {
    uint8_t len = d[i];
    uint8_t type = d[i + 1];
    if (len < 2 || i + len > total) {
      break;
    }
    if (type == kDescInterface && len >= 9) {
      in_kbd = d[i + 5] == kClassHid && d[i + 6] == kHidSubclassBoot &&
               d[i + 7] == kHidProtocolKeyboard;
      if (in_kbd) {
        k.iface = d[i + 2];
      }
    } else if (type == kDescEndpoint && len >= 7 && in_kbd && !k.found) {
      uint8_t addr = d[i + 2];
      uint8_t attr = d[i + 3];
      if ((addr & 0x80) != 0 && (attr & 3) == 3) {
        k.found = true;
        k.ep_addr = addr;
        k.mps = static_cast<uint16_t>(d[i + 4] | (d[i + 5] << 8));
        k.interval = d[i + 6];
      }
    }
    i += len;
  }
  return k;
}

/* Bulk endpoints of the first interface with the requested class triple. */
struct BulkScan {
  bool found = false;
  uint8_t cfg_value = 0;
  uint8_t iface = 0;
  uint8_t in_addr = 0;
  uint8_t out_addr = 0;
  uint16_t in_mps = 0;
  uint16_t out_mps = 0;
};

BulkScan find_bulk(const uint8_t* d, size_t total, uint8_t cls, uint8_t sub,
                   uint8_t proto) {
  BulkScan s;
  if (total >= 6) {
    s.cfg_value = d[5];
  }
  bool match = false;
  size_t i = 0;
  while (i + 2 <= total) {
    uint8_t len = d[i];
    uint8_t type = d[i + 1];
    if (len < 2 || i + len > total) {
      break;
    }
    if (type == kDescInterface && len >= 9) {
      if (s.in_addr && s.out_addr) break;
      s.in_addr = s.out_addr = 0;
      s.iface = d[i + 2];
      match = d[i + 3] == 0 && d[i + 5] == cls && d[i + 6] == sub &&
              d[i + 7] == proto;
    } else if (type == kDescEndpoint && len >= 7 && match) {
      uint8_t addr = d[i + 2];
      uint8_t attr = d[i + 3];
      uint16_t mps = static_cast<uint16_t>(d[i + 4] | (d[i + 5] << 8));
      if ((attr & 3) == 2 && (addr & 0xf) && !(addr & 0x70) && mps) {
        if ((addr & 0x80) != 0) {
          if (s.in_addr == 0) {
            s.in_addr = addr;
            s.in_mps = mps;
          }
        } else if (s.out_addr == 0) {
          s.out_addr = addr;
          s.out_mps = mps;
        }
      }
    }
    i += len;
  }
  s.found = s.in_addr != 0 && s.out_addr != 0;
  return s;
}

/* Set the boot-protocol keyboard configuration and arm its interrupt endpoint. */
bool configure_keyboard(UsbDev& d, const KeyboardInfo& kb) {
  /* Boot protocol and indefinite idle. A device may stall these; that's fine. */
  control(d.ep0, d.slot, 0x21, kReqSetProtocol, 0, kb.iface, 0, 0);
  control(d.ep0, d.slot, 0x21, kReqSetIdle, 0, kb.iface, 0, 0);

  /* Interrupt IN endpoint: DCI = 2 * endpoint number + 1. */
  unsigned ep_num = kb.ep_addr & 0xf;
  unsigned dci = 2 * ep_num + 1;
  unsigned interval;
  if (d.speed == kSpeedHigh || d.speed == kSpeedSuper) {
    interval = kb.interval > 0 ? kb.interval - 1 : 0; /* exponent already */
  } else {
    /* Low/Full speed: bInterval in frames → 2^n microframes, n = floor(log2) + 3. */
    unsigned b = kb.interval > 0 ? kb.interval : 1;
    unsigned lg = 0;
    while (b > 1) {
      b >>= 1;
      lg++;
    }
    interval = lg + 3;
  }
  if (interval > 15) {
    interval = 15;
  }
  uint32_t mps = kb.mps != 0 ? kb.mps : 8;

  uint8_t* reports_va = nullptr;
  uint64_t reports_pa = 0;
  if (!dma_page(&reports_va, &reports_pa)) {
    return false;
  }
  uint8_t* ring_page = nullptr;
  uint64_t ring_pa = 0;
  if (!dma_page(&ring_page, &ring_pa)) {
    return false;
  }
  Ring ring;
  ring.init(ring_page, ring_pa);
  for (unsigned i = 0; i < kHidInFlight; i++) {
    unsigned idx = ring.enq;
    ring.push(reports_pa + hid_report_off(idx), 8,
              (kTrbNormal << 10) | kTrbIoc);
  }

  unsigned max_dci = dci > d.max_dci ? dci : d.max_dci;
  memset(d.inctx, 0, 4096);
  ctx32(d.inctx, 4, 0x1 | (1u << dci)); /* add the slot and the endpoint */
  fill_slot_ctx(d, max_dci);
  uint32_t ep_base = (dci + 1) * hc.csz;
  ctx32(d.inctx, ep_base + 0, interval << 16);
  ctx32(d.inctx, ep_base + 4, (3u << 1) | (kEpInterruptIn << 3) | (mps << 16));
  ctx64(d.inctx, ep_base + 8, ring.pa | 1);
  ctx32(d.inctx, ep_base + 16, 8 | (mps << 16));
  dma_clean(d.inctx, 4096);

  if (command(kTrbConfigureEndpoint, d.inctx_pa, d.slot << 24, nullptr) !=
      kCcSuccess) {
    printf("xhci: configure endpoint failed\n");
    return false;
  }

  d.max_dci = max_dci;
  {
    IrqSave lock;
    hc.kb_slot = d.slot;
    hc.kb_dci = dci;
    hc.kb_halted = false;
    hc.kb_ring = ring;
    hc.kb_reports = reports_va;
    hc.kb_reports_pa = reports_pa;
    memset(hc.kb_prev, 0, sizeof(hc.kb_prev));
    hc.kb_prev_mods = 0;
    hc.kb_repeat_usage = 0;
    hc.kb_repeating = false;
    hc.kb_ready = true;
  }
  wr32(hc.db, 4 * d.slot, dci);
  printf("xhci: keyboard on port %u (slot %u, endpoint %u)\n", d.port, d.slot,
         ep_num);
  return true;
}

/* Same shape as KeyboardInfo; boot mouse uses protocol 2. */
using MouseInfo = KeyboardInfo;

/* kind: 0 = boot mouse (relative), 1 = HID tablet/pointer without boot. */
MouseInfo find_pointer(const uint8_t* d, size_t total, int kind) {
  MouseInfo m;
  if (total >= 6) {
    m.config_value = d[5];
  }
  bool in_ms = false;
  size_t i = 0;
  while (i + 2 <= total) {
    uint8_t len = d[i];
    uint8_t type = d[i + 1];
    if (len < 2 || i + len > total) {
      break;
    }
    if (type == kDescInterface && len >= 9) {
      const uint8_t cls = d[i + 5];
      const uint8_t sub = d[i + 6];
      const uint8_t proto = d[i + 7];
      if (kind == 0) {
        in_ms = cls == kClassHid && sub == kHidSubclassBoot &&
                proto == kHidProtocolMouse;
      } else {
        /* QEMU usb-tablet: HID, no boot subclass, protocol 0. */
        in_ms = cls == kClassHid && sub == 0 && proto == 0;
      }
      if (in_ms) {
        m.iface = d[i + 2];
      }
    } else if (type == kDescEndpoint && len >= 7 && in_ms && !m.found) {
      uint8_t addr = d[i + 2];
      uint8_t attr = d[i + 3];
      if ((addr & 0x80) != 0 && (attr & 3) == 3) {
        m.found = true;
        m.ep_addr = addr;
        m.mps = static_cast<uint16_t>(d[i + 4] | (d[i + 5] << 8));
        m.interval = d[i + 6];
      }
    }
    i += len;
  }
  return m;
}

MouseInfo find_mouse(const uint8_t* d, size_t total) {
  return find_pointer(d, total, 0);
}

MouseInfo find_tablet(const uint8_t* d, size_t total) {
  return find_pointer(d, total, 1);
}

bool configure_pointer(UsbDev& d, const MouseInfo& ms, bool absolute) {
  /* Report protocol for both: boot mouse reports are only 3 bytes and omit
   * the wheel. Report protocol keeps the boot-shaped payload and adds it. */
  control(d.ep0, d.slot, 0x21, kReqSetProtocol, 1, ms.iface, 0, 0);
  control(d.ep0, d.slot, 0x21, kReqSetIdle, 0, ms.iface, 0, 0);

  unsigned ep_num = ms.ep_addr & 0xf;
  unsigned dci = 2 * ep_num + 1;
  unsigned interval;
  if (d.speed == kSpeedHigh || d.speed == kSpeedSuper) {
    interval = ms.interval > 0 ? ms.interval - 1 : 0;
  } else {
    unsigned b = ms.interval > 0 ? ms.interval : 1;
    unsigned lg = 0;
    while (b > 1) {
      b >>= 1;
      lg++;
    }
    interval = lg + 3;
  }
  if (interval > 15) {
    interval = 15;
  }
  uint32_t mps = ms.mps != 0 ? ms.mps : 8;
  unsigned rep_len = mps < 8 ? mps : 8;

  uint8_t* reports_va = nullptr;
  uint64_t reports_pa = 0;
  if (!dma_page(&reports_va, &reports_pa)) {
    return false;
  }
  uint8_t* ring_page = nullptr;
  uint64_t ring_pa = 0;
  if (!dma_page(&ring_page, &ring_pa)) {
    return false;
  }
  Ring ring;
  ring.init(ring_page, ring_pa);
  for (unsigned i = 0; i < kHidInFlight; i++) {
    unsigned idx = ring.enq;
    memset(reports_va + hid_report_off(idx), 0, kHidReportStride);
    ring.push(reports_pa + hid_report_off(idx), rep_len,
              (kTrbNormal << 10) | kTrbIoc);
  }
  dma_clean(reports_va, 4096);

  unsigned max_dci = dci > d.max_dci ? dci : d.max_dci;
  memset(d.inctx, 0, 4096);
  ctx32(d.inctx, 4, 0x1 | (1u << dci));
  fill_slot_ctx(d, max_dci);
  uint32_t ep_base = (dci + 1) * hc.csz;
  ctx32(d.inctx, ep_base + 0, interval << 16);
  ctx32(d.inctx, ep_base + 4, (3u << 1) | (kEpInterruptIn << 3) | (mps << 16));
  ctx64(d.inctx, ep_base + 8, ring.pa | 1);
  ctx32(d.inctx, ep_base + 16, rep_len | (mps << 16));
  dma_clean(d.inctx, 4096);

  if (command(kTrbConfigureEndpoint, d.inctx_pa, d.slot << 24, nullptr) !=
      kCcSuccess) {
    printf("xhci: mouse configure endpoint failed\n");
    return false;
  }

  d.max_dci = max_dci;
  {
    IrqSave lock;
    hc.ms_slot = d.slot;
    hc.ms_dci = dci;
    hc.ms_halted = false;
    hc.ms_rep_len = rep_len;
    hc.ms_ring = ring;
    hc.ms_reports = reports_va;
    hc.ms_reports_pa = reports_pa;
    hc.ms_buttons = 0;
    hc.ms_absolute = absolute;
    hc.ms_abs_x = -1;
    hc.ms_abs_y = -1;
    hc.ms_ready = true;
  }
  wr32(hc.db, 4 * d.slot, dci);
  printf("xhci: %s on port %u (slot %u, endpoint %u)\n",
         absolute ? "tablet" : "mouse", d.port, d.slot, ep_num);
  return true;
}

bool ensure_bounce() {
  if (g_bounce != nullptr) {
    return true;
  }
#if BOARD_PCIE_DMA_LIMIT != 0
  auto p = pmm.alloc_contiguous_below(kBounceBytes / 4096,
                                      BOARD_PCIE_DMA_LIMIT, PageUse::Kernel);
#else
  auto p = pmm.alloc_contiguous(kBounceBytes / 4096, PageUse::Kernel);
#endif
  if (!p) {
    return false;
  }
  g_bounce = static_cast<uint8_t*>(*p);
  dma_clean(g_bounce, kBounceBytes);
  dma_inval(g_bounce, kBounceBytes);
  g_bounce_pa = virt_to_phys(reinterpret_cast<uintptr_t>(*p)) + pci.dma_offset();
  return true;
}

/*
 * Bulk rings and the bounce buffer are allocated at enumeration, not when a
 * class driver opens the device, so loading and unloading a module doesn't
 * allocate or free kernel pages.
 */
bool prepare_bulk(UsbDev& d) {
  if (d.bulk_in.trb == nullptr) {
    uint8_t* p = nullptr;
    uint64_t pa = 0;
    if (!dma_page(&p, &pa)) {
      return false;
    }
    d.bulk_in.init(p, pa);
    if (!dma_page(&p, &pa)) {
      return false;
    }
    d.bulk_out.init(p, pa);
  }
  return ensure_bounce();
}

/*
 * Enumerate a device on a root port or behind a USB 2.0 hub: address it,
 * read its descriptors, and configure hubs, boot keyboards, and pointers.
 */
bool enumerate_device(unsigned root_port, uint32_t route, unsigned depth,
                      unsigned parent_slot, unsigned parent_port,
                      unsigned tt_slot, unsigned tt_port, uint32_t speed);
bool enumerate_port(unsigned port);
void poll_hub(UsbDev& hub);

bool root_port_owned(unsigned port) {
  for (unsigned i = 0; i < g_nusb; i++) {
    if (g_usb[i].used && g_usb[i].parent_slot == 0 && g_usb[i].port == port) {
      return true;
    }
  }
  return false;
}

bool hub_port_owned(unsigned hub_slot, unsigned hp) {
  for (unsigned i = 0; i < g_nusb; i++) {
    if (g_usb[i].used && g_usb[i].parent_slot == hub_slot &&
        g_usb[i].parent_port == hp) {
      return true;
    }
  }
  return false;
}

void drop_device(UsbDev& d) {
  if (!d.used) {
    return;
  }
  unsigned slot = d.slot;
  d.used = false;
  if (g_storage_slot >= 0 && &d == &g_usb[g_storage_slot]) {
    g_storage_slot = -1;
  }
  /* Disconnect any children first if this device was a hub. */
  if (d.is_hub) {
    d.is_hub = false;
    for (unsigned i = 0; i < g_nusb; i++) {
      if (g_usb[i].used && g_usb[i].parent_slot == slot) {
        drop_device(g_usb[i]);
      }
    }
  }
  (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
  if (hc.kb_ready && hc.kb_slot == slot) {
    hc.kb_ready = false;
    hc.kb_prev_mods = 0;
    hc.kb_repeat_usage = 0;
    hc.kb_repeating = false;
  }
  if (hc.ms_ready && hc.ms_slot == slot) {
    hc.ms_ready = false;
  }
  if (d.parent_slot != 0) {
    printf("xhci: hub slot %u port %u: disconnected\n", d.parent_slot,
           d.parent_port);
  } else {
    printf("xhci: port %u: disconnected\n", d.port);
  }
}

void drop_port(unsigned port) {
  for (unsigned i = 0; i < g_nusb; i++) {
    if (g_usb[i].used && g_usb[i].parent_slot == 0 && g_usb[i].port == port) {
      drop_device(g_usb[i]);
    }
  }
}

void drop_hub_port(unsigned hub_slot, unsigned hp) {
  for (unsigned i = 0; i < g_nusb; i++) {
    if (g_usb[i].used && g_usb[i].parent_slot == hub_slot &&
        g_usb[i].parent_port == hp) {
      drop_device(g_usb[i]);
    }
  }
}

bool hub_get_port_status(UsbDev& hub, unsigned hp, uint16_t* st,
                         uint16_t* chg) {
  dma_inval(hub.buf, 4);
  if (!control(hub.ep0, hub.slot, 0xa3, kReqGetStatus, 0,
               static_cast<uint16_t>(hp), 4, hub.buf_pa)) {
    return false;
  }
  dma_inval(hub.buf, 4);
  *st = static_cast<uint16_t>(hub.buf[0] | (hub.buf[1] << 8));
  *chg = static_cast<uint16_t>(hub.buf[2] | (hub.buf[3] << 8));
  return true;
}

bool hub_set_port_feature(UsbDev& hub, unsigned hp, uint16_t feat) {
  return control(hub.ep0, hub.slot, 0x23, kReqSetFeature, feat,
                 static_cast<uint16_t>(hp), 0, 0);
}

bool hub_clear_port_feature(UsbDev& hub, unsigned hp, uint16_t feat) {
  return control(hub.ep0, hub.slot, 0x23, kReqClearFeature, feat,
                 static_cast<uint16_t>(hp), 0, 0);
}

bool configure_hub(UsbDev& d) {
  if (d.speed == kSpeedSuper) {
    /* Keyboards and mice use the USB 2.0 companion hub, not SuperSpeed. */
    return false;
  }
  dma_inval(d.buf, 9);
  if (!control(d.ep0, d.slot, 0xa0, kReqGetDescriptor,
               static_cast<uint16_t>(kDescHub << 8), 0, 9, d.buf_pa)) {
    printf("xhci: hub slot %u: get hub descriptor failed\n", d.slot);
    return false;
  }
  dma_inval(d.buf, 9);
  unsigned nports = d.buf[2];
  if (nports == 0) {
    return false;
  }
  if (nports > kMaxHubPorts) {
    nports = kMaxHubPorts;
  }
  uint16_t chars = static_cast<uint16_t>(d.buf[3] | (d.buf[4] << 8));
  unsigned ttt = (chars >> 5) & 3u;
  uint32_t pwr_ms = uint32_t(d.buf[5]) * 2u;
  if (pwr_ms < 50u) {
    pwr_ms = 50u;
  }
  if (pwr_ms > 150u) {
    pwr_ms = 150u;
  }

  /* Find the hub's status-change interrupt IN endpoint, if advertised. */
  unsigned hub_ep = 0;
  uint16_t hub_mps = 1;
  uint8_t hub_iv = 12;
  bool in_hub = false;
  for (size_t i = 0; i + 2 <= d.cfg_len;) {
    uint8_t len = d.cfg[i];
    uint8_t type = d.cfg[i + 1];
    if (len < 2 || i + len > d.cfg_len) {
      break;
    }
    if (type == kDescInterface && len >= 9) {
      in_hub = d.cfg[i + 5] == kClassHub;
    } else if (type == kDescEndpoint && len >= 7 && in_hub && hub_ep == 0) {
      uint8_t addr = d.cfg[i + 2];
      uint8_t attr = d.cfg[i + 3];
      if ((addr & 0x80) != 0 && (attr & 3) == 3) {
        hub_ep = addr & 0xf;
        hub_mps = static_cast<uint16_t>(d.cfg[i + 4] | (d.cfg[i + 5] << 8));
        hub_iv = d.cfg[i + 6];
      }
    }
    i += len;
  }

  unsigned dci = hub_ep != 0 ? (2 * hub_ep + 1) : 0;
  unsigned max_dci = dci > d.max_dci ? dci : d.max_dci;
  uint32_t add_flags = 0x1u;
  memset(d.inctx, 0, 4096);
  if (dci != 0) {
    uint8_t* rp = nullptr;
    uint64_t rpa = 0;
    if (!dma_page(&rp, &rpa)) {
      return false;
    }
    d.hub_ring.init(rp, rpa);
    unsigned interval = hub_iv > 0 ? hub_iv - 1 : 7;
    if (d.speed != kSpeedHigh) {
      unsigned b = hub_iv > 0 ? hub_iv : 16;
      unsigned lg = 0;
      while (b > 1) {
        b >>= 1;
        lg++;
      }
      interval = lg + 3;
    }
    if (interval > 15) {
      interval = 15;
    }
    uint32_t mps = hub_mps != 0 ? hub_mps : 1;
    add_flags |= 1u << dci;
    uint32_t ep_base = (dci + 1) * hc.csz;
    ctx32(d.inctx, ep_base + 0, interval << 16);
    ctx32(d.inctx, ep_base + 4,
          (3u << 1) | (kEpInterruptIn << 3) | (mps << 16));
    ctx64(d.inctx, ep_base + 8, d.hub_ring.pa | 1);
    ctx32(d.inctx, ep_base + 16, mps | (mps << 16));
  }
  ctx32(d.inctx, 4, add_flags);
  fill_slot_ctx(d, max_dci, true, nports, ttt);
  dma_clean(d.inctx, 4096);

  uint32_t code = command(kTrbConfigureEndpoint, d.inctx_pa, d.slot << 24,
                          nullptr);
  if (code != kCcSuccess) {
    printf("xhci: hub slot %u: configure failed (%u)\n", d.slot, code);
    return false;
  }
  d.max_dci = max_dci;
  d.is_hub = true;
  d.hub_ports = nports;
  memset(d.hub_fails, 0, sizeof(d.hub_fails));

  for (unsigned hp = 1; hp <= nports; hp++) {
    (void)hub_set_port_feature(d, hp, kHubFeatPortPower);
  }
  sleep_ms(pwr_ms);
  printf("xhci: hub on port %u (slot %u, %u ports)\n", d.port, d.slot, nports);
  return true;
}

void poll_hub(UsbDev& hub) {
  if (!hub.used || !hub.is_hub) {
    return;
  }
  for (unsigned hp = 1; hp <= hub.hub_ports; hp++) {
    uint16_t st = 0;
    uint16_t chg = 0;
    if (!hub_get_port_status(hub, hp, &st, &chg)) {
      continue;
    }
    if ((chg & 0x0001u) != 0) {
      (void)hub_clear_port_feature(hub, hp, kHubFeatCPortConn);
      hub.hub_fails[hp - 1] = 0;
    }
    if ((chg & 0x0002u) != 0) {
      (void)hub_clear_port_feature(hub, hp, kHubFeatCPortEnable);
    }
    if ((chg & 0x0004u) != 0) {
      (void)hub_clear_port_feature(hub, hp, kHubFeatCPortSuspend);
    }
    if ((chg & 0x0008u) != 0) {
      (void)hub_clear_port_feature(hub, hp, kHubFeatCPortOverCurrent);
    }
    if ((chg & 0x0010u) != 0) {
      (void)hub_clear_port_feature(hub, hp, kHubFeatCPortReset);
    }

    if ((st & 0x0001u) == 0) {
      hub.hub_fails[hp - 1] = 0;
      if (hub_port_owned(hub.slot, hp)) {
        drop_hub_port(hub.slot, hp);
      }
      continue;
    }
    if (hub_port_owned(hub.slot, hp) || hub.hub_fails[hp - 1] >= 3) {
      continue;
    }

    printf("xhci: hub slot %u port %u: device connected\n", hub.slot, hp);
    if (!hub_set_port_feature(hub, hp, kHubFeatPortReset)) {
      hub.hub_fails[hp - 1]++;
      continue;
    }
    bool reset_ok = false;
    for (int i = 0; i < 20; i++) {
      sleep_ms(10);
      if (!hub_get_port_status(hub, hp, &st, &chg)) {
        break;
      }
      if ((chg & 0x0010u) != 0 || ((st & 0x0010u) == 0 && (st & 0x0002u) != 0)) {
        reset_ok = true;
        break;
      }
    }
    (void)hub_clear_port_feature(hub, hp, kHubFeatCPortReset);
    sleep_ms(10);
    if (!reset_ok || !hub_get_port_status(hub, hp, &st, &chg) ||
        (st & 0x0002u) == 0) {
      printf("xhci: hub slot %u port %u: reset failed (st=%04x)\n", hub.slot,
             hp, st);
      hub.hub_fails[hp - 1]++;
      continue;
    }
    uint32_t child_speed = (st & 0x0200u)   ? kSpeedLow
                           : (st & 0x0400u) ? kSpeedHigh
                                            : kSpeedFull;
    uint32_t child_route =
        hub.route | ((hp & 0xfu) << (4u * hub.depth));
    unsigned child_tt_slot = hub.tt_slot;
    unsigned child_tt_port = hub.tt_port;
    if (child_tt_slot == 0 && hub.speed == kSpeedHigh &&
        (child_speed == kSpeedLow || child_speed == kSpeedFull)) {
      child_tt_slot = hub.slot;
      child_tt_port = hp;
    }
    if (!enumerate_device(hub.port, child_route, hub.depth + 1, hub.slot, hp,
                          child_tt_slot, child_tt_port, child_speed)) {
      hub.hub_fails[hp - 1]++;
    } else {
      hub.hub_fails[hp - 1] = 0;
    }
  }
}

uint8_t port_fails[16] = {};

/* Devices plugged in after probe (on root ports or behind hubs) show up here. */
void poll_ports() {
  if (!hc.running || hc.max_ports == 0) {
    return;
  }
  g_bulk_lock.lock();
  for (unsigned p = 1; p <= hc.max_ports && p < 16; p++) {
    if (p == hc.resetting_port) {
      continue;
    }
    uint32_t v = rd32(port_reg(p), 0);
    if ((v & kPortPp) == 0) {
      port_set(p, kPortPp);
      continue;
    }
    if ((v & kPortCsc) != 0) {
      port_fails[p] = 0;
    }
    port_clear_changes(p);
    if ((v & kPortCcs) == 0) {
      port_fails[p] = 0;
      if (root_port_owned(p)) {
        drop_port(p);
      }
      continue;
    }
    if (root_port_owned(p) || port_fails[p] >= 3) {
      continue;
    }
    if (!enumerate_port(p)) {
      port_fails[p]++;
    } else {
      port_fails[p] = 0;
    }
  }
  for (unsigned i = 0; i < g_nusb; i++) {
    if (g_usb[i].used && g_usb[i].is_hub) {
      poll_hub(g_usb[i]);
    }
  }
  drain();
  g_bulk_lock.unlock();
}

void recover_hid(bool mouse) {
  g_bulk_lock.lock();
  bool ready = mouse ? hc.ms_ready : hc.kb_ready;
  if (mouse) {
    hc.ms_halted = false;
  } else {
    hc.kb_halted = false;
  }
  if (ready) {
    unsigned slot = mouse ? hc.ms_slot : hc.kb_slot;
    unsigned dci = mouse ? hc.ms_dci : hc.kb_dci;
    unsigned rep_len = mouse ? hc.ms_rep_len : 8;
    Ring& ring = mouse ? hc.ms_ring : hc.kb_ring;
    uint64_t reports_pa = mouse ? hc.ms_reports_pa : hc.kb_reports_pa;
    uint32_t err = mouse ? hc.ms_err_code : hc.kb_err_code;
    printf("xhci: %s endpoint error (%u), recovering\n",
           mouse ? "mouse" : "keyboard", err);
    (void)command(kTrbResetEndpoint, 0,
                  (slot << 24) | (static_cast<uint32_t>(dci) << 16), nullptr);
    ring.init(reinterpret_cast<uint8_t*>(ring.trb), ring.pa);
    (void)command(kTrbSetTrDequeue, ring.pa | ring.cycle,
                  (slot << 24) | (static_cast<uint32_t>(dci) << 16), nullptr);
    for (unsigned i = 0; i < kHidInFlight; i++) {
      unsigned idx = ring.enq;
      ring.push(reports_pa + hid_report_off(idx), rep_len,
                (kTrbNormal << 10) | kTrbIoc);
    }
    wr32(hc.db, 4 * slot, dci);
  }
  g_bulk_lock.unlock();
}

void poll_thread(void*) {
  if (!probe()) {
    return;
  }
  unsigned tick = 0;
  for (;;) {
    drain();
    keyboard_autorepeat_tick();
    if (hc.ms_halted) {
      recover_hid(true);
    }
    if (hc.kb_halted) {
      recover_hid(false);
    }
    if ((tick++ % 25u) == 0) {
      poll_ports();
      safety_usb_storage_attach();
    }
    scheduler.delay(1);
  }
}

bool enumerate_device(unsigned root_port, uint32_t route, unsigned depth,
                      unsigned parent_slot, unsigned parent_port,
                      unsigned tt_slot, unsigned tt_port, uint32_t speed) {
  int idx = -1;
  for (unsigned i = 0; i < g_nusb; i++) {
    if (!g_usb[i].used) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx < 0) {
    if (g_nusb >= kMaxUsb) {
      printf("xhci: port %u: device table full\n", root_port);
      return false;
    }
    idx = static_cast<int>(g_nusb);
  }
  uint32_t mps0 = default_mps(speed);

  uint32_t slot = 0;
  uint32_t code = command(kTrbEnableSlot, 0, 0, &slot);
  if (code != kCcSuccess) {
    printf("xhci: enable slot failed (%u)\n", code);
    return false;
  }

  UsbDev& d = g_usb[idx];
  d = UsbDev{};
  uint8_t* ep0_page = nullptr;
  uint64_t ep0_pa = 0;
  if (!dma_page(&d.devctx, &d.devctx_pa) || !dma_page(&d.inctx, &d.inctx_pa) ||
      !dma_page(&ep0_page, &ep0_pa) || !dma_page(&d.buf, &d.buf_pa)) {
    printf("xhci: out of memory for port %u\n", root_port);
    (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
    return false;
  }
  d.ep0.init(ep0_page, ep0_pa);
  d.port = root_port;
  d.route = route;
  d.depth = depth;
  d.parent_slot = parent_slot;
  d.parent_port = parent_port;
  d.tt_slot = tt_slot;
  d.tt_port = tt_port;
  d.slot = slot;
  d.max_dci = 1;
  d.speed = speed;

  hc.dcbaa[slot] = d.devctx_pa;
  dma_clean(&hc.dcbaa[slot], sizeof(uint64_t));

  /* Input context: add slot (0) and EP0 (1). */
  memset(d.inctx, 0, 4096);
  ctx32(d.inctx, 4, 0x3);
  fill_slot_ctx(d, 1);
  uint32_t ep0_base = 2 * hc.csz;
  ctx32(d.inctx, ep0_base + 4, (3u << 1) | (kEpControl << 3) | (mps0 << 16));
  ctx64(d.inctx, ep0_base + 8, ep0_pa | 1);
  ctx32(d.inctx, ep0_base + 16, 8);
  dma_clean(d.inctx, 4096);

  code = command(kTrbAddressDevice, d.inctx_pa, slot << 24, nullptr);
  if (code != kCcSuccess) {
    printf("xhci: address device failed (%u)\n", code);
    (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
    return false;
  }

  /* Full-speed devices may use 8/16/32/64-byte EP0 packets; read 8 bytes
   * first and update EP0 MPS via Evaluate Context if it differs from 8. */
  if (speed == kSpeedFull) {
    if (!get_descriptor(d.ep0, slot, kDescDevice, 0, 8, d.buf, d.buf_pa)) {
      (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
      return false;
    }
    uint32_t actual_mps = d.buf[7];
    if (actual_mps != 0 && actual_mps != mps0) {
      memset(d.inctx, 0, 4096);
      ctx32(d.inctx, 4, 0x2); /* evaluate EP0 only */
      ctx32(d.inctx, ep0_base + 4,
            (3u << 1) | (kEpControl << 3) | (actual_mps << 16));
      dma_clean(d.inctx, 4096);
      (void)command(kTrbEvaluateContext, d.inctx_pa, slot << 24, nullptr);
    }
  }

  if (!get_descriptor(d.ep0, slot, kDescDevice, 0, 18, d.buf, d.buf_pa)) {
    (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
    return false;
  }
  d.dev_class = d.buf[4];
  d.vid = static_cast<uint16_t>(d.buf[8] | (d.buf[9] << 8));
  d.pid = static_cast<uint16_t>(d.buf[10] | (d.buf[11] << 8));

  if (!get_descriptor(d.ep0, slot, kDescConfig, 0, 9, d.buf, d.buf_pa)) {
    (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
    return false;
  }
  uint16_t total = static_cast<uint16_t>(d.buf[2] | (d.buf[3] << 8));
  if (total > sizeof(d.cfg)) {
    total = sizeof(d.cfg);
  }
  if (!get_descriptor(d.ep0, slot, kDescConfig, 0, total, d.buf, d.buf_pa)) {
    (void)command(kTrbDisableSlot, 0, slot << 24, nullptr);
    return false;
  }
  memcpy(d.cfg, d.buf, total);
  d.cfg_len = total;

  d.used = true;
  if (static_cast<unsigned>(idx) == g_nusb) {
    g_nusb++;
  }
  printf("xhci: port %u: usb device %04x:%04x (slot %u, class %02x, speed %u)\n",
         root_port, d.vid, d.pid, slot, d.dev_class, speed);

  uint8_t cfg_val = total >= 6 ? d.cfg[5] : 1;
  if (d.dev_class == kClassHub && depth < 3) {
    if (control(d.ep0, d.slot, 0x00, kReqSetConfiguration, cfg_val, 0, 0, 0) &&
        configure_hub(d)) {
      poll_hub(d);
    }
    return true;
  }

  if (find_bulk(d.cfg, d.cfg_len, 0x08, 0x06, 0x50).found &&
      !prepare_bulk(d)) {
    printf("xhci: port %u: no memory for bulk transfers\n", root_port);
  }

  KeyboardInfo kb = find_keyboard(d.cfg, total);
  MouseInfo ms = find_mouse(d.cfg, total);
  bool absolute = false;
  /* process_tablet_report() parses QEMU usb-tablet (0627:0001) 6-byte reports.
   * Do not match arbitrary sub=0/proto=0 HID interfaces such as keyboard
   * consumer-control / multimedia keys, which would otherwise clobber a real
   * boot mouse. */
  if (!ms.found && d.vid == 0x0627u && d.pid == 0x0001u) {
    ms = find_tablet(d.cfg, total);
    absolute = ms.found;
  }
  const bool want_kb = kb.found && !hc.kb_ready;
  const bool want_ms = ms.found && (!hc.ms_ready || (hc.ms_absolute && !absolute));
  if (want_kb || want_ms) {
    if (!control(d.ep0, d.slot, 0x00, kReqSetConfiguration, cfg_val, 0, 0, 0)) {
      printf("xhci: port %u: set configuration failed\n", root_port);
      return true;
    }
  }
  if (want_kb) {
    if (!configure_keyboard(d, kb)) {
      printf("xhci: port %u: keyboard setup failed\n", root_port);
    }
  }
  if (want_ms) {
    if (!configure_pointer(d, ms, absolute)) {
      printf("xhci: port %u: pointer setup failed\n", root_port);
    }
  }
  return true;
}

bool enumerate_port(unsigned port) {
  uint32_t speed = 0;
  if (!reset_port(port, &speed)) {
    return false;
  }
  return enumerate_device(port, 0, 0, 0, 0, 0, 0, speed);
}

/* Configure the bulk IN and OUT endpoints for a class driver. */
bool open_bulk(UsbDev& d, const BulkScan& s) {
  if (!control(d.ep0, d.slot, 0x00, kReqSetConfiguration, s.cfg_value, 0, 0,
               0)) {
    return false;
  }
  if (!prepare_bulk(d)) {
    return false;
  }
  d.ep_in_addr = s.in_addr;
  d.ep_out_addr = s.out_addr;
  d.dci_in = static_cast<uint8_t>(2 * (s.in_addr & 0xf) + 1);
  d.dci_out = static_cast<uint8_t>(2 * (s.out_addr & 0xf));
  unsigned max_dci = d.dci_in > d.dci_out ? d.dci_in : d.dci_out;
  if (d.max_dci > max_dci) {
    max_dci = d.max_dci;
  }

  memset(d.inctx, 0, 4096);
  ctx32(d.inctx, 4, 0x1 | (1u << d.dci_in) | (1u << d.dci_out));
  fill_slot_ctx(d, max_dci);
  uint32_t out_base = (d.dci_out + 1) * hc.csz;
  ctx32(d.inctx, out_base + 4,
        (3u << 1) | (kEpBulkOut << 3) | (uint32_t(s.out_mps) << 16));
  ctx64(d.inctx, out_base + 8, d.bulk_out.pa | 1);
  ctx32(d.inctx, out_base + 16, 4096);
  uint32_t in_base = (d.dci_in + 1) * hc.csz;
  ctx32(d.inctx, in_base + 4,
        (3u << 1) | (kEpBulkIn << 3) | (uint32_t(s.in_mps) << 16));
  ctx64(d.inctx, in_base + 8, d.bulk_in.pa | 1);
  ctx32(d.inctx, in_base + 16, 4096);
  dma_clean(d.inctx, 4096);

  if (command(kTrbConfigureEndpoint, d.inctx_pa, d.slot << 24, nullptr) !=
      kCcSuccess) {
    printf("xhci: configure bulk endpoints failed\n");
    return false;
  }
  d.max_dci = max_dci;
  d.bulk_open = true;
  return true;
}

/* A previous owner may have died between the command, data and status
 * stages. Reset only the mass-storage interface and its two bulk pipes. */
bool reset_storage(UsbDev& d, uint8_t iface) {
  return control(d.ep0, d.slot, 0x21, 0xff, 0, iface, 0, 0) &&
         control(d.ep0, d.slot, 0x02, kReqClearFeature, 0, d.ep_in_addr, 0, 0) &&
         control(d.ep0, d.slot, 0x02, kReqClearFeature, 0, d.ep_out_addr, 0, 0);
}

int open_mass_storage() {
  if (g_storage_handle >= 0) {
    return -1;
  }
  for (unsigned i = 0; i < g_nusb; i++) {
    UsbDev& d = g_usb[i];
    if (!d.used) {
      continue;
    }
    BulkScan s = find_bulk(d.cfg, d.cfg_len, 0x08, 0x06, 0x50);
    if (!s.found) {
      continue;
    }
    if (d.bulk_open ? !reset_storage(d, s.iface) : !open_bulk(d, s)) {
      return -1;
    }
    g_storage_slot = static_cast<int>(i);
    g_storage_handle = static_cast<int>(g_next_handle++ & 0x7fffffffu);
    return g_storage_handle;
  }
  return -1;
}

/* Clear a halted endpoint and move its dequeue pointer past the stalled TRB. */
void recover_endpoint(UsbDev& d, bool in) {
  uint8_t addr = in ? d.ep_in_addr : d.ep_out_addr;
  uint8_t dci = in ? d.dci_in : d.dci_out;
  Ring& r = in ? d.bulk_in : d.bulk_out;
  control(d.ep0, d.slot, 0x02, kReqClearFeature, 0 /* ENDPOINT_HALT */, addr,
          0, 0);
  command(kTrbResetEndpoint, 0, (d.slot << 24) | (uint32_t(dci) << 16),
          nullptr);
  /* Resume at the producer position, with its cycle state. */
  command(kTrbSetTrDequeue, (r.pa + uint64_t(r.enq) * 16) | r.cycle,
          (d.slot << 24) | (uint32_t(dci) << 16), nullptr);
}

/* One bulk transfer of at most kBounceBytes, in 4 KiB TRBs. */
bool bulk_chunk(UsbDev& d, bool in, uint8_t* kva, uint32_t len) {
  Ring& r = in ? d.bulk_in : d.bulk_out;
  uint8_t dci = in ? d.dci_in : d.dci_out;
  if (!in) {
    memcpy(g_bounce, kva, len);
    dma_clean(g_bounce, len);
  }
  uint64_t last = 0;
  for (uint32_t off = 0; off < len; off += 4096) {
    uint32_t n = len - off < 4096 ? len - off : 4096;
    bool more = off + n < len;
    last = r.push(g_bounce_pa + off, n,
                  (kTrbNormal << 10) | (more ? kTrbChain : kTrbIoc));
  }
  {
    IrqSave lock;
    hc.xfer_done = false;
    hc.xfer_wait_slot = d.slot;
    hc.xfer_wait_dci = dci;
  }
  wr32(hc.db, 4 * d.slot, dci);
  if (!wait_for(
          [&] {
            return hc.xfer_done &&
                   (hc.xfer_ptr == last || hc.xfer_code != kCcSuccess);
          },
          kTimeout)) {
    IrqSave lock;
    hc.xfer_wait_slot = 0;
    hc.xfer_wait_dci = 0;
    printf("xhci: bulk %s timed out\n", in ? "in" : "out");
    return false;
  }
  uint32_t code = hc.xfer_code;
  {
    IrqSave lock;
    hc.xfer_wait_slot = 0;
    hc.xfer_wait_dci = 0;
  }
  if (code == kCcStall) {
    recover_endpoint(d, in);
    return false;
  }
  /* A short IN completion leaves a tail from the previous DMA transfer.
   * This API promises an exact length, never expose that tail to a driver. */
  if (code != kCcSuccess || hc.xfer_residual != 0) {
    printf("xhci: bulk %s failed (%u)\n", in ? "in" : "out", code);
    return false;
  }
  if (in) {
    dma_inval(g_bounce, len);
    memcpy(kva, g_bounce, len);
  }
  return true;
}

bool bulk_xfer(UsbDev& d, bool in, uint8_t* kva, uint32_t len) {
  for (uint32_t off = 0; off < len;) {
    uint32_t n = len - off < kBounceBytes ? len - off
                                           : static_cast<uint32_t>(kBounceBytes);
    if (!bulk_chunk(d, in, kva + off, n)) {
      return false;
    }
    off += n;
  }
  return true;
}

}  // namespace

bool probe() {
  Pci::Dev d;
  if (!pci.find_class(0x0c, 0x03, 0x30, &d)) {
    return false;
  }
  printf("xhci: pci %02x:%02x.%x %04x:%04x\n", d.bus, d.dev, d.fn, d.vendor,
         d.device);

  /* Quiesce the controller, then load firmware, then assign the BAR.
   * Bus master stays off until the firmware call has finished. */
  pci.load_vl805_firmware(d);
  uint64_t bar = 0;
  uint64_t bar_size = 0;
  if (!pci.memory_bar(d, 0, &bar, &bar_size)) {
    printf("xhci: no memory BAR0\n");
    return false;
  }
  printf("xhci: BAR0 at %#llx size %#llx\n", (unsigned long long)bar,
         (unsigned long long)bar_size);
  pci.enable_memory_and_bus_master(d);

  volatile uint8_t* cap =
      reinterpret_cast<volatile uint8_t*>(phys_to_virt(bar));
  uint8_t caplen = *cap;
  uint32_t hcs1 = rd32(cap, kCapHcsParams1);
  uint32_t hcs2 = rd32(cap, kCapHcsParams2);
  uint32_t hcc1 = rd32(cap, kCapHccParams1);
  uint32_t max_slots = hcs1 & 0xff;
  hc.max_ports = (hcs1 >> 24) & 0xff;
  hc.csz = (hcc1 & 4) ? 64 : 32;
  hc.op = cap + caplen;
  hc.db = cap + (rd32(cap, kCapDboff) & ~3u);
  hc.rt = cap + (rd32(cap, kCapRtsoff) & ~0x1fu);
  uint32_t nscratch = ((hcs2 >> 27) & 0x1f) | (((hcs2 >> 21) & 0x1f) << 5);
  printf("xhci: %u ports, %u slots, context size %u, %u scratchpads\n",
         hc.max_ports, max_slots, hc.csz, nscratch);

  /* Stop and reset the controller. */
  wr32(hc.op, kOpUsbCmd, rd32(hc.op, kOpUsbCmd) & ~kCmdRun);
  if (!wait_for([&] { return (rd32(hc.op, kOpUsbSts) & kStsHch) != 0; },
                kTimeout)) {
    printf("xhci: halt timed out\n");
    return false;
  }
  wr32(hc.op, kOpUsbCmd, rd32(hc.op, kOpUsbCmd) | kCmdHcRst);
  if (!wait_for([&] {
        return (rd32(hc.op, kOpUsbCmd) & kCmdHcRst) == 0 &&
               (rd32(hc.op, kOpUsbSts) & kStsCnr) == 0;
      },
                kTimeout)) {
    printf("xhci: reset timed out\n");
    return false;
  }

  /* Enable all slots the controller supports. */
  wr32(hc.op, kOpConfig, max_slots);

  /* DCBAA, plus scratchpad pages if the controller asks for them. */
  uint8_t* dcbaa_page = nullptr;
  if (!dma_page(&dcbaa_page, &hc.dcbaa_pa)) {
    return false;
  }
  hc.dcbaa = reinterpret_cast<uint64_t*>(dcbaa_page);
  if (nscratch > 0) {
    uint8_t* arr = nullptr;
    uint64_t arr_pa = 0;
    if (!dma_page(&arr, &arr_pa)) {
      return false;
    }
    auto* entries = reinterpret_cast<uint64_t*>(arr);
    for (uint32_t i = 0; i < nscratch && i < 512; i++) {
      uint8_t* p = nullptr;
      uint64_t pa = 0;
      if (!dma_page(&p, &pa)) {
        return false;
      }
      entries[i] = pa;
    }
    dma_clean(arr, 4096);
    hc.dcbaa[0] = arr_pa;
  }
  dma_clean(dcbaa_page, 4096);
  wr64(hc.op, kOpDcbaap, hc.dcbaa_pa);

  /* Command ring. */
  uint8_t* cmd_page = nullptr;
  uint64_t cmd_pa = 0;
  if (!dma_page(&cmd_page, &cmd_pa)) {
    return false;
  }
  hc.cmd.init(cmd_page, cmd_pa);
  wr64(hc.op, kOpCrcr, cmd_pa | 1); /* RCS = 1 */
  printf("xhci: crcr %#llx dcbaa %#llx\n", (unsigned long long)cmd_pa,
         (unsigned long long)hc.dcbaa_pa);

  /* Event ring with one segment, through the ERST table. */
  uint8_t* ev_page = nullptr;
  uint64_t ev_pa = 0;
  uint8_t* erst_page = nullptr;
  uint64_t erst_pa = 0;
  if (!dma_page(&ev_page, &ev_pa) || !dma_page(&erst_page, &erst_pa)) {
    return false;
  }
  hc.ev.trb = reinterpret_cast<Trb*>(ev_page);
  hc.ev.pa = ev_pa;
  hc.ev.deq = 0;
  hc.ev.ccs = 1;
  /* Drop dirty zeros so a later eviction cannot overwrite a completion. */
  dma_clean(ev_page, 4096);
  auto* erst = reinterpret_cast<volatile uint64_t*>(erst_page);
  erst[0] = ev_pa;
  *reinterpret_cast<volatile uint32_t*>(erst_page + 8) = kRingTrbs;
  dma_clean(erst_page, 16);
  wr32(hc.rt, kIr0 + kIrErstSz, 1);
  wr64(hc.rt, kIr0 + kIrErdp, ev_pa);
  wr64(hc.rt, kIr0 + kIrErstBa, erst_pa);
  wr32(hc.rt, kIr0 + kIrImod, 0);

  /* Interrupts from the controller. */
  hc.irq = pci.intx_irq(d);
  if (hc.irq == 0) {
    printf("xhci: no interrupt pin\n");
    return false;
  }
  if (kfailed(IrqRegistry::register_irq(hc.irq, irq_handler, nullptr, "xhci"))) {
    printf("xhci: cannot register IRQ %u\n", hc.irq);
    return false;
  }
#ifdef DAVEOS_BOARD_RPI4
  /* Leave the GIC line masked. It is level-triggered through the PCIe
   * interrupt block, and an unacked status bit wedges the scheduler.
   * poll_thread drains the event ring. */
#else
  Intc::enable_irq(hc.irq);
#endif
  wr32(hc.rt, kIr0 + kIrIman, rd32(hc.rt, kIr0 + kIrIman) | 2); /* IE */

  /* Run. */
  wr32(hc.op, kOpUsbCmd, rd32(hc.op, kOpUsbCmd) | kCmdRun | kCmdIntE);
  if (!wait_for([&] { return (rd32(hc.op, kOpUsbSts) & kStsHch) == 0; },
                kTimeout)) {
    printf("xhci: controller did not start\n");
    return false;
  }
  hc.running = true;

  bool powered = false;
  for (unsigned p = 1; p <= hc.max_ports && p < 16; p++) {
    if ((rd32(port_reg(p), 0) & kPortPp) == 0) {
      port_set(p, kPortPp);
      powered = true;
    }
  }
  if (powered) {
    sleep_ms(20);
  }

  // Flight can already be trying to claim storage. As in poll_ports(),
  // finish configuring the device before exposing its bulk endpoints.
  MutexGuard guard(g_bulk_lock);
  for (unsigned p = 1; p <= hc.max_ports; p++) {
    (void)enumerate_port(p);
  }
  if (!hc.kb_ready) {
    printf("xhci: no keyboard found\n");
  }
  return true;
}

void start_poll() {
  void* stack = thread_alloc_kstack();
  /* Below init (10) so USB bring-up cannot hold the console off. */
  if (stack == nullptr ||
      !scheduler.create("xhci", poll_thread, nullptr, 20, stack,
                        THREAD_KSTACK_SIZE)) {
    thread_free_kstack(stack);
    printf("xhci: port poll failed\n");
  }
}

}  // namespace Xhci

/* Exported to class-driver modules (see usb_api.h). */
extern "C" {

int daveos_usb_open_mass_storage(void) {
  if (!Xhci::hc.running) {
    return -1;
  }
  MutexGuard guard(Xhci::g_bulk_lock);
  return Xhci::open_mass_storage();
}

int daveos_usb_bulk(int handle, int dir_in, void* data, uint32_t len) {
  MutexGuard guard(Xhci::g_bulk_lock);
  if (handle < 0 || handle != Xhci::g_storage_handle ||
      Xhci::g_storage_slot < 0 || data == nullptr) {
    return -1;
  }
  Xhci::UsbDev& d = Xhci::g_usb[Xhci::g_storage_slot];
  if (!d.used || !d.bulk_open) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }
  bool ok = Xhci::ensure_bounce() &&
            Xhci::bulk_xfer(d, dir_in != 0, static_cast<uint8_t*>(data), len);
  return ok ? 0 : -1;
}

void daveos_usb_close(int handle) {
  MutexGuard guard(Xhci::g_bulk_lock);
  if (handle >= 0 && handle == Xhci::g_storage_handle) {
    Xhci::g_storage_slot = -1;
    Xhci::g_storage_handle = -1;
  }
}

}  // extern "C"
