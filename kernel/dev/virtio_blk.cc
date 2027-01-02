#include "virtio_blk.h"

#include "block.h"
#include "board.h"
#include "cpu.h"
#include "intc.h"
#include "irq_registry.h"
#include "irqsave.h"
#include "kprof.h"
#include "physmem.h"
#include "pmm.h"
#include "thread.h"
#include "timer.h"
#include "tombstone.h"
#include "uart.h"

#include <new>
#include <stddef.h>
#include <string.h>

extern "C" char _end[];

namespace {

constexpr uint32_t VIRTIO_MAGIC = 0x74726976u;
constexpr uint32_t VIRTIO_VERSION_MODERN = 2;
constexpr uint32_t VIRTIO_DEV_BLK = 2;

constexpr uint32_t VIRTIO_STATUS_ACK = 1;
constexpr uint32_t VIRTIO_STATUS_DRIVER = 2;
constexpr uint32_t VIRTIO_STATUS_FEATURES_OK = 8;
constexpr uint32_t VIRTIO_STATUS_DRIVER_OK = 4;
constexpr uint32_t VIRTIO_STATUS_FAILED = 128;

constexpr uint32_t VIRTIO_BLK_F_RO = 5;
constexpr uint32_t VIRTIO_BLK_F_FLUSH = 9;
constexpr uint32_t VIRTIO_BLK_T_IN = 0;
constexpr uint32_t VIRTIO_BLK_T_OUT = 1;
constexpr uint32_t VIRTIO_BLK_T_FLUSH = 4;

constexpr uint32_t VIRTIO_MMIO_INT_VRING = 1;

constexpr uint32_t REG_MAGIC = 0x000 / 4;
constexpr uint32_t REG_VERSION = 0x004 / 4;
constexpr uint32_t REG_DEVICE_ID = 0x008 / 4;
constexpr uint32_t REG_DEVICE_FEATURES = 0x010 / 4;
constexpr uint32_t REG_DEVICE_FEATURES_SEL = 0x014 / 4;
constexpr uint32_t REG_DRIVER_FEATURES = 0x020 / 4;
constexpr uint32_t REG_DRIVER_FEATURES_SEL = 0x024 / 4;
constexpr uint32_t REG_QUEUE_SEL = 0x030 / 4;
constexpr uint32_t REG_QUEUE_NUM_MAX = 0x034 / 4;
constexpr uint32_t REG_QUEUE_NUM = 0x038 / 4;
constexpr uint32_t REG_QUEUE_READY = 0x044 / 4;
constexpr uint32_t REG_QUEUE_NOTIFY = 0x050 / 4;
constexpr uint32_t REG_INTERRUPT_STATUS = 0x060 / 4;
constexpr uint32_t REG_INTERRUPT_ACK = 0x064 / 4;
constexpr uint32_t REG_STATUS = 0x070 / 4;
constexpr uint32_t REG_QUEUE_DESC_LOW = 0x080 / 4;
constexpr uint32_t REG_QUEUE_DESC_HIGH = 0x084 / 4;
constexpr uint32_t REG_QUEUE_DRIVER_LOW = 0x090 / 4;
constexpr uint32_t REG_QUEUE_DRIVER_HIGH = 0x094 / 4;
constexpr uint32_t REG_QUEUE_DEVICE_LOW = 0x0a0 / 4;
constexpr uint32_t REG_QUEUE_DEVICE_HIGH = 0x0a4 / 4;
constexpr uint32_t REG_CONFIG = 0x100 / 4;

constexpr uint16_t VIRTQ_DESC_F_NEXT = 1;
constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;

constexpr uint16_t QUEUE_SIZE = 64;

struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
};

struct VirtqAvail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[QUEUE_SIZE];
  uint16_t used_event;
};

struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};

struct VirtqUsed {
  uint16_t flags;
  uint16_t idx;
  VirtqUsedElem ring[QUEUE_SIZE];
  uint16_t avail_event;
};

struct BlkReqHdr {
  uint32_t type;
  uint32_t reserved;
  uint64_t sector;
};

/* One page layout: desc | avail | used | hdr | status */
struct QueueLayout {
  VirtqDesc desc[QUEUE_SIZE];
  VirtqAvail avail;
  uint8_t pad0[2];
  VirtqUsed used;
  BlkReqHdr hdr;
  uint8_t status;
};

static_assert(sizeof(QueueLayout) <= PAGE_SIZE);

uint32_t mmio_read(volatile uint32_t* mmio, uint32_t reg) {
  return mmio[reg];
}

void mmio_write(volatile uint32_t* mmio, uint32_t reg, uint32_t val) {
  mmio[reg] = val;
}

void write_pa64(volatile uint32_t* mmio, uint32_t low_reg, uint64_t pa) {
  mmio_write(mmio, low_reg, static_cast<uint32_t>(pa));
  mmio_write(mmio, low_reg + 1, static_cast<uint32_t>(pa >> 32));
}

void irq_trampoline(void* arg) {
  if (arg != nullptr) {
    static_cast<VirtioBlk*>(arg)->handle_irq();
  }
}

bool used_advanced(QueueLayout* q, uint16_t last_used) {
  cpu_dcache_invalidate_va(reinterpret_cast<uintptr_t>(&q->used.idx));
  cpu_memory_barrier();
  return q->used.idx != last_used;
}

}  // namespace

std::unique_ptr<VirtioBlk> VirtioBlk::probe() {
  for (uint32_t i = 0; i < BOARD_VIRTIO_MMIO_COUNT; i++) {
    uintptr_t va =
        BOARD_VIRTIO_MMIO_BASE + static_cast<uintptr_t>(i) * BOARD_VIRTIO_MMIO_SIZE;
    auto* mmio = reinterpret_cast<volatile uint32_t*>(va);
    if (mmio_read(mmio, REG_MAGIC) != VIRTIO_MAGIC) {
      continue;
    }
    if (mmio_read(mmio, REG_VERSION) != VIRTIO_VERSION_MODERN) {
      continue;
    }
    if (mmio_read(mmio, REG_DEVICE_ID) != VIRTIO_DEV_BLK) {
      continue;
    }
    auto dev = std::unique_ptr<VirtioBlk>(new (std::nothrow) VirtioBlk());
    if (!dev) {
      return nullptr;
    }
    if (!dev->init(va, i)) {
      continue;
    }
    uart.puts("virtio-blk: mmio ok\n");
    return dev;
  }
  return nullptr;
}

VirtioBlk::~VirtioBlk() {
  if (mmio_ != nullptr) {
    /* Reset the device and confirm it stopped before freeing DMA pages. */
    mmio_write(mmio_, REG_STATUS, 0);
    cpu_memory_barrier();
    (void)mmio_read(mmio_, REG_STATUS);
    mmio_ = nullptr;
  }
  if (irq_registered_) {
    IrqRegistry::unregister_irq(irq_);
    irq_registered_ = false;
  }
  if (queue_page_ != nullptr) {
    pmm.free(queue_page_);
    queue_page_ = nullptr;
  }
  if (data_page_ != nullptr) {
    pmm.free(data_page_);
    data_page_ = nullptr;
  }
}

KStatus VirtioBlk::init(uintptr_t mmio_va, uint32_t slot) {
  mmio_ = reinterpret_cast<volatile uint32_t*>(mmio_va);
  irq_ = BOARD_IRQ_VIRTIO_BASE + slot;
  mmio_write(mmio_, REG_STATUS, 0);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

  /* Modern transport requires VIRTIO_F_VERSION_1 (bit 32). Accept FLUSH
   * only when the device offers it, so a flush request is defined. */
  (void)VIRTIO_BLK_F_RO;
  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 0);
  uint32_t offered = mmio_read(mmio_, REG_DEVICE_FEATURES);
  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 1);
  (void)mmio_read(mmio_, REG_DEVICE_FEATURES);
  uint32_t accept = 0;
  if ((offered & (1u << VIRTIO_BLK_F_FLUSH)) != 0) {
    accept |= 1u << VIRTIO_BLK_F_FLUSH;
    flush_ok_ = true;
  }
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 0);
  mmio_write(mmio_, REG_DRIVER_FEATURES, accept);
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 1);
  mmio_write(mmio_, REG_DRIVER_FEATURES, 1u); /* VERSION_1 */

  uint32_t st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_FEATURES_OK;
  mmio_write(mmio_, REG_STATUS, st);
  if ((mmio_read(mmio_, REG_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return kerr(KError::Inval);
  }

  uint64_t capacity = 0;
  capacity |= static_cast<uint64_t>(mmio_read(mmio_, REG_CONFIG));
  capacity |= static_cast<uint64_t>(mmio_read(mmio_, REG_CONFIG + 1)) << 32;
  if (capacity == 0 || capacity > 0xffffffffu) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return kerr(KError::Inval);
  }
  nblocks_ = static_cast<uint32_t>(capacity);

  mmio_write(mmio_, REG_QUEUE_SEL, 0);
  uint32_t qmax = mmio_read(mmio_, REG_QUEUE_NUM_MAX);
  if (qmax < QUEUE_SIZE) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return kerr(KError::Inval);
  }
  queue_size_ = QUEUE_SIZE;
  mmio_write(mmio_, REG_QUEUE_NUM, queue_size_);

  auto qpage = pmm.alloc();
  if (!qpage) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return kerr(KError::Nomem);
  }
  queue_page_ = *qpage;
  memset(queue_page_, 0, PAGE_SIZE);

  auto dpage = pmm.alloc();
  if (!dpage) {
    pmm.free(queue_page_);
    queue_page_ = nullptr;
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return kerr(KError::Nomem);
  }
  data_page_ = *dpage;

  auto* q = static_cast<QueueLayout*>(queue_page_);
  uintptr_t qpa = virt_to_phys(reinterpret_cast<uintptr_t>(queue_page_));
  uintptr_t desc_pa = qpa + offsetof(QueueLayout, desc);
  uintptr_t avail_pa = qpa + offsetof(QueueLayout, avail);
  uintptr_t used_pa = qpa + offsetof(QueueLayout, used);

  write_pa64(mmio_, REG_QUEUE_DESC_LOW, desc_pa);
  write_pa64(mmio_, REG_QUEUE_DRIVER_LOW, avail_pa);
  write_pa64(mmio_, REG_QUEUE_DEVICE_LOW, used_pa);
  mmio_write(mmio_, REG_QUEUE_READY, 1);

  st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_DRIVER_OK;
  mmio_write(mmio_, REG_STATUS, st);
  (void)q;
  next_avail_ = 0;

  if (!kfailed(IrqRegistry::register_irq(irq_, irq_trampoline, this,
                                        "virtio-blk"))) {
    Intc::enable_irq(irq_);
    irq_registered_ = true;
  }
  return kok();
}

void VirtioBlk::handle_irq() {
  if (mmio_ == nullptr) {
    return;
  }
  /* ACK so further VRING interrupts can fire. */
  uint32_t isr = mmio_read(mmio_, REG_INTERRUPT_STATUS);
  if (isr != 0) {
    mmio_write(mmio_, REG_INTERRUPT_ACK, isr);
  }
  /* irq_entry holds the kernel lock here, so waiter_ is stable. */
  if (waiter_ != nullptr) {
    scheduler.wake_io(*waiter_);
  }
}

namespace {
/* Re-check interval for a lost interrupt (one scheduler tick). */
constexpr unsigned kWaitTicks = 1000; /* 10 s at 100 Hz */
}  // namespace

void VirtioBlk::wait_completion(uint16_t last_used) {
  auto* q = static_cast<QueueLayout*>(queue_page_);
  if (kernel_panicking()) {
    /* Tombstone writes run with IRQs off, so the completion IRQ cannot
     * wake a sleeper. Poll the used ring instead. */
    for (unsigned spin = 0; spin < 4000000u; spin++) {
      if (used_advanced(q, last_used)) {
        return;
      }
      cpu_relax();
    }
    return;
  }
  if (scheduler.started_flag() == 0) {
    /* Boot, before the scheduler runs: nothing can block, so poll. WFI
     * between checks so HVF can deschedule the vCPU. */
    for (unsigned spin = 0; spin < 4000000u; spin++) {
      if (used_advanced(q, last_used)) {
        return;
      }
      if (irq_registered_ && (spin & 63u) == 0u) {
        cpu_wait_for_interrupt();
      }
    }
    return;
  }
  /*
   * Block instead of holding the kernel lock through the device wait. The
   * virtio IRQ is taken on CPU 0, and its handler needs the kernel lock, so
   * a waiter that kept the lock would stall CPU 0 for the whole request.
   * handle_irq wakes us. The one-tick sleep re-checks in case an interrupt
   * is lost. lock_ is held across the wait, so one request waits at a time.
   */
  for (unsigned tries = 0; tries < kWaitTicks; tries++) {
    IrqSave lock;
    if (used_advanced(q, last_used)) {
      return;
    }
    waiter_ = scheduler.current;
    scheduler.sleep_current(1);
    thread_block();
    waiter_ = nullptr;
  }
}

KStatus VirtioBlk::xfer_phys(uint32_t sector, uintptr_t phys_addr,
                             uint32_t byte_len, bool write) {
  if (mmio_ == nullptr || queue_page_ == nullptr || byte_len == 0) {
    return kerr(KError::Inval);
  }
  /* Serialize: park yields, and ext4 reuses shared DMA bounce buffers. */
  const bool take_lock = scheduler.current != nullptr;
  if (take_lock) {
    lock_.lock();
  }
  KStatus st = xfer_phys_locked(sector, phys_addr, byte_len, write);
  if (take_lock) {
    lock_.unlock();
  }
  return st;
}

/* One request on the queue. The caller holds lock_ (or runs before the
 * scheduler, where there is no lock). */
KStatus VirtioBlk::xfer_phys_locked(uint32_t sector, uintptr_t phys_addr,
                                    uint32_t byte_len, bool write) {
  auto* q = static_cast<QueueLayout*>(queue_page_);
  uint16_t head = 0;
  uint16_t d1 = 1;
  uint16_t d2 = 2;

  q->hdr.type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
  q->hdr.reserved = 0;
  q->hdr.sector = sector;
  q->status = 0xff;

  uintptr_t qpa = virt_to_phys(reinterpret_cast<uintptr_t>(queue_page_));

  q->desc[head].addr = qpa + offsetof(QueueLayout, hdr);
  q->desc[head].len = sizeof(BlkReqHdr);
  q->desc[head].flags = VIRTQ_DESC_F_NEXT;
  q->desc[head].next = d1;

  q->desc[d1].addr = phys_addr;
  q->desc[d1].len = byte_len;
  q->desc[d1].flags =
      static_cast<uint16_t>(VIRTQ_DESC_F_NEXT | (write ? 0 : VIRTQ_DESC_F_WRITE));
  q->desc[d1].next = d2;

  q->desc[d2].addr = qpa + offsetof(QueueLayout, status);
  q->desc[d2].len = 1;
  q->desc[d2].flags = VIRTQ_DESC_F_WRITE;
  q->desc[d2].next = 0;

  uint16_t last_used = q->used.idx;
  uint16_t avail_idx = next_avail_;
  q->avail.ring[avail_idx % QUEUE_SIZE] = head;
  cpu_memory_barrier();
  next_avail_ = static_cast<uint16_t>(avail_idx + 1);
  q->avail.idx = next_avail_;
  cpu_memory_barrier();

  mmio_write(mmio_, REG_QUEUE_NOTIFY, 0);

  uint64_t wait_t0 = timer.count();
  wait_completion(last_used);
  KProf::add_blk_wait_ns(timer.cnt_to_ns(timer.count() - wait_t0));
  KProf::add_blk_req(byte_len);

  KStatus st = kok();
  if (!used_advanced(q, last_used)) {
    /* Reset the device on timeout so it cannot DMA into caller buffers or
     * reused descriptors after we return an error. */
    mmio_write(mmio_, REG_STATUS, 0);
    cpu_memory_barrier();
    (void)mmio_read(mmio_, REG_STATUS);
    mmio_ = nullptr;
    st = kerr(KError::Fault);
  } else if (q->status != 0) {
    st = kerr(KError::Fault);
  }
  return st;
}

KStatus VirtioBlk::flush() {
  if (mmio_ == nullptr || queue_page_ == nullptr || !flush_ok_) {
    return kok();
  }
  const bool take_lock = scheduler.current != nullptr;
  if (take_lock) {
    lock_.lock();
  }
  KStatus st = flush_locked();
  if (take_lock) {
    lock_.unlock();
  }
  return st;
}

/* VIRTIO_BLK_T_FLUSH has a header and a status byte, and no data. */
KStatus VirtioBlk::flush_locked() {
  auto* q = static_cast<QueueLayout*>(queue_page_);
  q->hdr.type = VIRTIO_BLK_T_FLUSH;
  q->hdr.reserved = 0;
  q->hdr.sector = 0;
  q->status = 0xff;

  uintptr_t qpa = virt_to_phys(reinterpret_cast<uintptr_t>(queue_page_));
  q->desc[0].addr = qpa + offsetof(QueueLayout, hdr);
  q->desc[0].len = sizeof(BlkReqHdr);
  q->desc[0].flags = VIRTQ_DESC_F_NEXT;
  q->desc[0].next = 1;

  q->desc[1].addr = qpa + offsetof(QueueLayout, status);
  q->desc[1].len = 1;
  q->desc[1].flags = VIRTQ_DESC_F_WRITE;
  q->desc[1].next = 0;

  uint16_t avail_idx = next_avail_;
  q->avail.ring[avail_idx % QUEUE_SIZE] = 0;
  cpu_memory_barrier();
  next_avail_ = static_cast<uint16_t>(avail_idx + 1);
  q->avail.idx = next_avail_;
  cpu_memory_barrier();

  uint16_t last_used = q->used.idx;
  mmio_write(mmio_, REG_QUEUE_NOTIFY, 0);
  wait_completion(last_used);
  if (!used_advanced(q, last_used) || q->status != 0) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus VirtioBlk::xfer(uint32_t sector, void* buf, bool write) {
  if (mmio_ == nullptr || queue_page_ == nullptr || data_page_ == nullptr) {
    return kerr(KError::Inval);
  }
  /* data_page_ is one bounce buffer shared by every request. Hold lock_ from
   * the copy in until the copy out; releasing it earlier let another request
   * overwrite the page before this thread copied its data out. */
  const bool take_lock = scheduler.current != nullptr;
  if (take_lock) {
    lock_.lock();
  }
  if (write) {
    memcpy(data_page_, buf, BLOCK_SIZE);
  }
  uintptr_t dpa = virt_to_phys(reinterpret_cast<uintptr_t>(data_page_));
  KStatus st = xfer_phys_locked(sector, dpa, BLOCK_SIZE, write);
  if (st && !write) {
    memcpy(buf, data_page_, BLOCK_SIZE);
  }
  if (take_lock) {
    lock_.unlock();
  }
  return st;
}

KStatus VirtioBlk::read(uint32_t block, std::span<uint8_t> out) {
  if (block >= nblocks_ || out.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return read_sectors(block, 1, out.data());
}

KStatus VirtioBlk::write(uint32_t block, std::span<const uint8_t> in) {
  if (block >= nblocks_ || in.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return write_sectors(block, 1, in.data());
}

KStatus VirtioBlk::read_sectors(uint32_t sector, uint32_t count, void* out) {
  if (count == 0) {
    return kok();
  }
  if (out == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, count);
  uintptr_t va = reinterpret_cast<uintptr_t>(out);
  size_t total_bytes = static_cast<size_t>(count) * BLOCK_SIZE;
  /* Direct DMA only for PMM pages above _end; bounce for kernel image
   * addresses (.data/.bss) — DMA there races the CPU cache / nearby globals. */
  const uintptr_t safe_lo = reinterpret_cast<uintptr_t>(_end);
  const uintptr_t pa = virt_to_phys(va);
  const bool direct_ram =
      va >= safe_lo && PhysMem::contains_phys_range(pa, total_bytes);
  if (direct_ram) {
    constexpr uint32_t k_max_chunk_sectors = 512u; /* 256 KiB per notify */
    uint32_t cur = sector;
    uint32_t rem = count;
    uintptr_t p = va;
    while (rem > 0) {
      uint32_t n = rem > k_max_chunk_sectors ? k_max_chunk_sectors : rem;
      uint32_t chunk_bytes = n * static_cast<uint32_t>(BLOCK_SIZE);
      if (auto st = xfer_phys(cur, virt_to_phys(p), chunk_bytes, false); !st) {
        return st;
      }
      cur += n;
      rem -= n;
      p += chunk_bytes;
    }
    block_note_io(false, count);
    return kok();
  }
  auto* dst = static_cast<uint8_t*>(out);
  for (uint32_t i = 0; i < count; i++) {
    if (auto st = xfer(sector + i, dst + static_cast<size_t>(i) * BLOCK_SIZE, false);
        !st) {
      return st;
    }
  }
  block_note_io(false, count);
  return kok();
}

KStatus VirtioBlk::write_sectors(uint32_t sector, uint32_t count,
                                 const void* in) {
  if (count == 0) {
    return kok();
  }
  if (in == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, count);
  uintptr_t va = reinterpret_cast<uintptr_t>(in);
  size_t total_bytes = static_cast<size_t>(count) * BLOCK_SIZE;
  const uintptr_t safe_lo = reinterpret_cast<uintptr_t>(_end);
  const uintptr_t pa = virt_to_phys(va);
  const bool direct_ram =
      va >= safe_lo && PhysMem::contains_phys_range(pa, total_bytes);
  if (direct_ram) {
    constexpr uint32_t k_max_chunk_sectors = 512u; /* 256 KiB per notify */
    uint32_t cur = sector;
    uint32_t rem = count;
    uintptr_t p = va;
    while (rem > 0) {
      uint32_t n = rem > k_max_chunk_sectors ? k_max_chunk_sectors : rem;
      uint32_t chunk_bytes = n * static_cast<uint32_t>(BLOCK_SIZE);
      if (auto st = xfer_phys(cur, virt_to_phys(p), chunk_bytes, true); !st) {
        return st;
      }
      cur += n;
      rem -= n;
      p += chunk_bytes;
    }
    block_note_io(true, count);
    return kok();
  }
  const auto* src = static_cast<const uint8_t*>(in);
  uint8_t tmp[BLOCK_SIZE];
  for (uint32_t i = 0; i < count; i++) {
    memcpy(tmp, src + static_cast<size_t>(i) * BLOCK_SIZE, BLOCK_SIZE);
    if (auto st = xfer(sector + i, tmp, true); !st) {
      return st;
    }
  }
  block_note_io(true, count);
  return kok();
}
