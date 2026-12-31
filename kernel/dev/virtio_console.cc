#include "virtio_console.h"

#include "board.h"
#include "cpu.h"
#include "intc.h"
#include "irq_registry.h"
#include "irqsave.h"
#include "poll.h"
#include "pmm.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "thread.h"
#include "tty_vmin.h"
#include "uaccess.h"
#include "uart.h"
#include "vfs.h"
#include "vmm.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr uint32_t VIRTIO_MAGIC = 0x74726976u;
constexpr uint32_t VIRTIO_VERSION_MODERN = 2;
constexpr uint32_t VIRTIO_DEV_CONSOLE = 3;

constexpr uint32_t VIRTIO_STATUS_ACK = 1;
constexpr uint32_t VIRTIO_STATUS_DRIVER = 2;
constexpr uint32_t VIRTIO_STATUS_FEATURES_OK = 8;
constexpr uint32_t VIRTIO_STATUS_DRIVER_OK = 4;
constexpr uint32_t VIRTIO_STATUS_FAILED = 128;

constexpr uint32_t VIRTIO_CONSOLE_F_SIZE = 0;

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
constexpr uint32_t REG_QUEUE_DRIVER_LOW = 0x090 / 4;
constexpr uint32_t REG_QUEUE_DEVICE_LOW = 0x0a0 / 4;
constexpr uint32_t REG_CONFIG = 0x100 / 4;

constexpr uint32_t VIRTIO_MMIO_INT_VRING = 1;
constexpr uint32_t VIRTIO_MMIO_INT_CONFIG = 2;

constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;
constexpr uint16_t QUEUE_SIZE = 8;
constexpr size_t k_rx_slot = 256;
constexpr size_t k_tx_slot = PAGE_SIZE / QUEUE_SIZE;
constexpr size_t k_sw_rx_cap = 2048;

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

struct QueueLayout {
  VirtqDesc desc[QUEUE_SIZE];
  VirtqAvail avail;
  uint8_t pad0[2];
  VirtqUsed used;
};

static_assert(sizeof(QueueLayout) <= PAGE_SIZE);
static_assert(QUEUE_SIZE * k_rx_slot <= PAGE_SIZE);

uint32_t mmio_read(volatile uint32_t* mmio, uint32_t reg) { return mmio[reg]; }

void mmio_write(volatile uint32_t* mmio, uint32_t reg, uint32_t val) {
  mmio[reg] = val;
}

void write_pa64(volatile uint32_t* mmio, uint32_t low_reg, uint64_t pa) {
  mmio_write(mmio, low_reg, static_cast<uint32_t>(pa));
  mmio_write(mmio, low_reg + 1, static_cast<uint32_t>(pa >> 32));
}

class ConsoleDev {
 public:
  [[nodiscard]] bool init(uintptr_t va, uint32_t slot);
  void handle_irq();

  [[nodiscard]] bool is_ready() const { return ready_; }
  void get_winsize(uint16_t* rows, uint16_t* cols) const;
  void set_winsize(uint16_t rows, uint16_t cols);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  void write_kernel(const char* data, size_t len);
  void queue_input(const char* data, size_t len);
  void drain_rx();
  void recheck_reader();
  void on_vtime();
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  void poll_subscribe(PollWaiter& w);
  void poll_unsubscribe(PollWaiter& w);

 private:
  static bool cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] bool setup_queue(uint32_t qidx, void* qpage);
  void post_rx(uint16_t slot);
  void drain_rx_ring();
  void drain_tx_ring();
  void push_byte(char c);
  size_t pop_bytes(char* dst, size_t n);
  void try_complete_reader();
  void wake_pollers();
  void refresh_size_from_config();
  void notify_sigwinch();
  [[nodiscard]] bool tx_bytes(const char* data, size_t len);

  volatile uint32_t* mmio_ = nullptr;
  uint32_t irq_ = 0;
  bool ready_ = false;
  bool irq_registered_ = false;
  bool have_size_ = false;
  uint16_t rows_ = 24;
  uint16_t cols_ = 80;

  void* rx_qpage_ = nullptr;
  void* tx_qpage_ = nullptr;
  void* rx_bufs_ = nullptr;
  void* tx_buf_ = nullptr;
  uint16_t rx_avail_ = 0;
  uint16_t tx_avail_ = 0;
  uint16_t rx_last_used_ = 0;
  uint16_t tx_last_used_ = 0;

  char sw_rx_[k_sw_rx_cap]{};
  size_t sw_head_ = 0;
  size_t sw_tail_ = 0;
  size_t sw_used_ = 0;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;
  PollWaitQueue pollers_{};
};

ConsoleDev g_con;

void irq_trampoline(void* arg) {
  if (arg != nullptr) {
    static_cast<ConsoleDev*>(arg)->handle_irq();
  }
}

bool ConsoleDev::setup_queue(uint32_t qidx, void* qpage) {
  mmio_write(mmio_, REG_QUEUE_SEL, qidx);
  uint32_t qmax = mmio_read(mmio_, REG_QUEUE_NUM_MAX);
  if (qmax < QUEUE_SIZE) {
    return false;
  }
  mmio_write(mmio_, REG_QUEUE_NUM, QUEUE_SIZE);
  memset(qpage, 0, PAGE_SIZE);
  uintptr_t qpa = virt_to_phys(reinterpret_cast<uintptr_t>(qpage));
  write_pa64(mmio_, REG_QUEUE_DESC_LOW, qpa);
  write_pa64(mmio_, REG_QUEUE_DRIVER_LOW,
             qpa + offsetof(QueueLayout, avail));
  write_pa64(mmio_, REG_QUEUE_DEVICE_LOW, qpa + offsetof(QueueLayout, used));
  mmio_write(mmio_, REG_QUEUE_READY, 1);
  return true;
}

void ConsoleDev::post_rx(uint16_t slot) {
  auto* q = static_cast<QueueLayout*>(rx_qpage_);
  auto* bufs = static_cast<uint8_t*>(rx_bufs_);
  uint8_t* b = bufs + static_cast<size_t>(slot) * k_rx_slot;
  uintptr_t bpa = virt_to_phys(reinterpret_cast<uintptr_t>(b));
  q->desc[slot].addr = bpa;
  q->desc[slot].len = static_cast<uint32_t>(k_rx_slot);
  q->desc[slot].flags = VIRTQ_DESC_F_WRITE;
  q->desc[slot].next = 0;
  uint16_t idx = rx_avail_;
  q->avail.ring[idx % QUEUE_SIZE] = slot;
  cpu_memory_barrier();
  rx_avail_ = static_cast<uint16_t>(idx + 1);
  q->avail.idx = rx_avail_;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&q->desc[slot]));
  cpu_dcache_clean_va(
      reinterpret_cast<uintptr_t>(&q->avail.ring[idx % QUEUE_SIZE]));
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&q->avail.idx));
  cpu_memory_barrier();
  mmio_write(mmio_, REG_QUEUE_SEL, 0);
  mmio_write(mmio_, REG_QUEUE_NOTIFY, 0);
}

void ConsoleDev::push_byte(char c) {
  if (!console_accept_input(&c)) {
    return;
  }
  if (sw_used_ >= k_sw_rx_cap) {
    return;
  }
  sw_rx_[sw_tail_] = c;
  sw_tail_ = (sw_tail_ + 1) % k_sw_rx_cap;
  sw_used_++;
  console_note_queued_byte();
}

size_t ConsoleDev::pop_bytes(char* dst, size_t n) {
  size_t got = 0;
  while (got < n && sw_used_ > 0) {
    dst[got++] = sw_rx_[sw_head_];
    sw_head_ = (sw_head_ + 1) % k_sw_rx_cap;
    sw_used_--;
  }
  return got;
}

void ConsoleDev::wake_pollers() { pollers_.wake_all(); }

void ConsoleDev::try_complete_reader() {
  if (reader_wait_ == nullptr) {
    return;
  }
  const int act = console_reader_action(sw_used_, reader_len_);
  if (act == -2) {
    return;
  }
  char tmp[64];
  size_t n = 0;
  if (act > 0) {
    size_t want = static_cast<size_t>(act);
    if (want > sizeof(tmp)) {
      want = sizeof(tmp);
    }
    if (want > reader_len_) {
      want = reader_len_;
    }
    n = pop_bytes(tmp, want);
  }
  Process* saved = Process::current;
  Process::current = reader_proc_;
  if (reader_proc_ != nullptr && reader_proc_->as.root != nullptr) {
    reader_proc_->as.activate();
  }
  uintptr_t buf = reader_buf_;
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  reader_len_ = 0;
  bool ok = n == 0 || UAccess::copyout(buf, tmp, n).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (!ok) {
    for (size_t i = 0; i < n && sw_used_ < k_sw_rx_cap; i++) {
      sw_head_ = (sw_head_ + k_sw_rx_cap - 1) % k_sw_rx_cap;
      sw_rx_[sw_head_] = tmp[n - 1 - i];
      sw_used_++;
    }
  }
  thread_complete_io(*t, ok ? static_cast<int64_t>(n) : int64_t{-1});
  scheduler.wake(*t);
}

bool ConsoleDev::cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<ConsoleDev*>(ctx);
  IrqSave lock;
  if (self->reader_wait_ != t) {
    return false;
  }
  self->reader_wait_ = nullptr;
  self->reader_proc_ = nullptr;
  self->reader_buf_ = 0;
  self->reader_len_ = 0;
  console_vtime_disarm();
  return true;
}

void ConsoleDev::drain_rx_ring() {
  auto* q = static_cast<QueueLayout*>(rx_qpage_);
  auto* bufs = static_cast<uint8_t*>(rx_bufs_);
  /* Hypervisor DMA updates used.idx; pull that line out of D-cache. */
  cpu_dcache_invalidate_va(reinterpret_cast<uintptr_t>(&q->used.idx));
  while (rx_last_used_ != q->used.idx) {
    cpu_memory_barrier();
    cpu_dcache_invalidate_va(reinterpret_cast<uintptr_t>(
        &q->used.ring[rx_last_used_ % QUEUE_SIZE]));
    uint16_t u = static_cast<uint16_t>(rx_last_used_ % QUEUE_SIZE);
    uint32_t id = q->used.ring[u].id;
    uint32_t len = q->used.ring[u].len;
    rx_last_used_ = static_cast<uint16_t>(rx_last_used_ + 1);
    if (id < QUEUE_SIZE) {
      if (len > 0) {
        if (len > k_rx_slot) {
          len = static_cast<uint32_t>(k_rx_slot);
        }
        uint8_t* b = bufs + static_cast<size_t>(id) * k_rx_slot;
        for (uint32_t i = 0; i < len; i++) {
          push_byte(static_cast<char>(b[i]));
        }
      }
      post_rx(static_cast<uint16_t>(id));
    }
  }
  try_complete_reader();
  wake_pollers();
}

void ConsoleDev::drain_tx_ring() {
  auto* q = static_cast<QueueLayout*>(tx_qpage_);
  cpu_dcache_invalidate_va(reinterpret_cast<uintptr_t>(&q->used.idx));
  while (tx_last_used_ != q->used.idx) {
    cpu_memory_barrier();
    tx_last_used_ = static_cast<uint16_t>(tx_last_used_ + 1);
  }
}

void ConsoleDev::refresh_size_from_config() {
  if (!have_size_ || mmio_ == nullptr) {
    return;
  }
  uint32_t w0 = mmio_read(mmio_, REG_CONFIG);
  uint16_t cols = static_cast<uint16_t>(w0 & 0xffffu);
  uint16_t rows = static_cast<uint16_t>((w0 >> 16) & 0xffffu);
  if (cols == 0) {
    cols = 80;
  }
  if (rows == 0) {
    rows = 24;
  }
  if (cols == cols_ && rows == rows_) {
    return;
  }
  cols_ = cols;
  rows_ = rows;
  notify_sigwinch();
}

void ConsoleDev::notify_sigwinch() {
  Process::signal_ctty(VFS_RDEV_CONSOLE, DAVEOS_SIGWINCH);
}

void ConsoleDev::handle_irq() {
  if (mmio_ == nullptr) {
    return;
  }
  uint32_t isr = mmio_read(mmio_, REG_INTERRUPT_STATUS);
  if (isr != 0) {
    mmio_write(mmio_, REG_INTERRUPT_ACK, isr);
  }
  if ((isr & VIRTIO_MMIO_INT_CONFIG) != 0) {
    refresh_size_from_config();
  }
  if ((isr & VIRTIO_MMIO_INT_VRING) != 0) {
    drain_rx_ring();
    drain_tx_ring();
  }
}

bool ConsoleDev::tx_bytes(const char* data, size_t len) {
  if (mmio_ == nullptr || tx_qpage_ == nullptr || tx_buf_ == nullptr ||
      data == nullptr || len == 0) {
    return false;
  }
  size_t off = 0;
  while (off < len) {
    drain_tx_ring();
    uint16_t in_flight = static_cast<uint16_t>(tx_avail_ - tx_last_used_);
    for (unsigned spin = 0; spin < 100000u && in_flight >= QUEUE_SIZE; spin++) {
      cpu_memory_barrier();
      drain_tx_ring();
      in_flight = static_cast<uint16_t>(tx_avail_ - tx_last_used_);
    }
    if (in_flight >= QUEUE_SIZE) {
      return false;
    }
    uint16_t slot = static_cast<uint16_t>(tx_avail_ % QUEUE_SIZE);
    size_t chunk = len - off;
    if (chunk > k_tx_slot) {
      chunk = k_tx_slot;
    }
    // The bounded completion wait can expire while QEMU still owns the
    // descriptor. Keep its bytes intact until the FIFO returns this slot.
    auto* buffer = static_cast<uint8_t*>(tx_buf_) + slot * k_tx_slot;
    memcpy(buffer, data + off, chunk);
    auto* q = static_cast<QueueLayout*>(tx_qpage_);
    uintptr_t bpa = virt_to_phys(reinterpret_cast<uintptr_t>(buffer));
    q->desc[slot].addr = bpa;
    q->desc[slot].len = static_cast<uint32_t>(chunk);
    q->desc[slot].flags = 0;
    q->desc[slot].next = 0;
    uint16_t idx = tx_avail_;
    q->avail.ring[idx % QUEUE_SIZE] = slot;
    cpu_memory_barrier();
    tx_avail_ = static_cast<uint16_t>(idx + 1);
    q->avail.idx = tx_avail_;
    cpu_memory_barrier();
    mmio_write(mmio_, REG_QUEUE_SEL, 1);
    mmio_write(mmio_, REG_QUEUE_NOTIFY, 1);
    for (unsigned spin = 0; spin < 1000000u; spin++) {
      cpu_memory_barrier();
      if (tx_last_used_ != q->used.idx) {
        break;
      }
    }
    drain_tx_ring();
    off += chunk;
  }
  return true;
}

bool ConsoleDev::init(uintptr_t va, uint32_t slot) {
  mmio_ = reinterpret_cast<volatile uint32_t*>(va);
  irq_ = BOARD_IRQ_VIRTIO_BASE + slot;

  mmio_write(mmio_, REG_STATUS, 0);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 0);
  uint32_t f0 = mmio_read(mmio_, REG_DEVICE_FEATURES);
  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 1);
  (void)mmio_read(mmio_, REG_DEVICE_FEATURES);

  uint32_t want0 = 0;
  if ((f0 & (1u << VIRTIO_CONSOLE_F_SIZE)) != 0) {
    want0 |= (1u << VIRTIO_CONSOLE_F_SIZE);
    have_size_ = true;
  }
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 0);
  mmio_write(mmio_, REG_DRIVER_FEATURES, want0);
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 1);
  mmio_write(mmio_, REG_DRIVER_FEATURES, 1u); /* VERSION_1 */

  uint32_t st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_FEATURES_OK;
  mmio_write(mmio_, REG_STATUS, st);
  if ((mmio_read(mmio_, REG_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  if (have_size_) {
    uint32_t w0 = mmio_read(mmio_, REG_CONFIG);
    cols_ = static_cast<uint16_t>(w0 & 0xffffu);
    rows_ = static_cast<uint16_t>((w0 >> 16) & 0xffffu);
    if (cols_ == 0) {
      cols_ = 80;
    }
    if (rows_ == 0) {
      rows_ = 24;
    }
  }

  auto rxq = pmm.alloc();
  auto txq = pmm.alloc();
  auto rxb = pmm.alloc();
  auto txb = pmm.alloc();
  if (!rxq || !txq || !rxb || !txb) {
    if (rxq) {
      pmm.free(*rxq);
    }
    if (txq) {
      pmm.free(*txq);
    }
    if (rxb) {
      pmm.free(*rxb);
    }
    if (txb) {
      pmm.free(*txb);
    }
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }
  rx_qpage_ = *rxq;
  tx_qpage_ = *txq;
  rx_bufs_ = *rxb;
  tx_buf_ = *txb;

  if (!setup_queue(0, rx_qpage_) || !setup_queue(1, tx_qpage_)) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  rx_avail_ = 0;
  tx_avail_ = 0;
  rx_last_used_ = 0;
  tx_last_used_ = 0;

  st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_DRIVER_OK;
  mmio_write(mmio_, REG_STATUS, st);

  for (uint16_t i = 0; i < QUEUE_SIZE; i++) {
    post_rx(i);
  }

  if (!kfailed(IrqRegistry::register_irq(irq_, irq_trampoline, this,
                                        "virtio-console"))) {
    Intc::enable_irq(irq_);
    irq_registered_ = true;
  }

  ready_ = true;
  return true;
}

void ConsoleDev::get_winsize(uint16_t* rows, uint16_t* cols) const {
  if (rows != nullptr) {
    *rows = rows_;
  }
  if (cols != nullptr) {
    *cols = cols_;
  }
}

void ConsoleDev::set_winsize(uint16_t rows, uint16_t cols) {
  if (rows == 0) {
    rows = 24;
  }
  if (cols == 0) {
    cols = 80;
  }
  if (rows == rows_ && cols == cols_) {
    return;
  }
  rows_ = rows;
  cols_ = cols;
  notify_sigwinch();
}

KResult<int64_t> ConsoleDev::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (auto st = Process::tty_check_read(); !st) {
    return kerr_t<int64_t>(st.error());
  }
  IrqSave lock;
  drain_rx_ring();
  const ConsoleTermBits bits = console_term_bits();
  const bool nb = io_nonblock_now();
  const TtyMin d = tty_min_decision(bits.canon, bits.vmin, bits.vtime, sw_used_,
                                    len, nb, false);
  if (d == TtyMin::ReadyZero) {
    console_vtime_disarm();
    return int64_t{0};
  }
  if (d == TtyMin::Ready) {
    console_vtime_disarm();
    char tmp[64];
    size_t want = len < sizeof(tmp) ? len : sizeof(tmp);
    size_t n = pop_bytes(tmp, want);
    if (!UAccess::copyout(user_buf, tmp, n)) {
      for (size_t i = 0; i < n && sw_used_ < k_sw_rx_cap; i++) {
        sw_head_ = (sw_head_ + k_sw_rx_cap - 1) % k_sw_rx_cap;
        sw_rx_[sw_head_] = tmp[n - 1 - i];
        sw_used_++;
      }
      return kerr_t<int64_t>(KError::Fault);
    }
    return static_cast<int64_t>(n);
  }
  if (reader_wait_ != nullptr || nb || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  reader_wait_ = scheduler.current;
  reader_proc_ = Process::current;
  reader_buf_ = user_buf;
  reader_len_ = len;
  thread_arm_io_cancel(*scheduler.current, &ConsoleDev::cancel_reader_io, this,
                       0, true);
  scheduler.current->state = THREAD_WAITING;
  if (d == TtyMin::WaitTimer) {
    console_arm_vtime();
  }
  return kerr_t<int64_t>(KError::IoBlock);
}

void ConsoleDev::recheck_reader() {
  IrqSave lock;
  drain_rx_ring();
  try_complete_reader();
  wake_pollers();
}

void ConsoleDev::on_vtime() {
  IrqSave lock;
  if (reader_wait_ == nullptr) {
    console_tty_clear_force();
    return;
  }
  try_complete_reader();
  wake_pollers();
}

KResult<int64_t> ConsoleDev::write(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (auto st = Process::tty_check_write(); !st) {
    return kerr_t<int64_t>(st.error());
  }
  char tmp[128];
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sizeof(tmp)) {
      chunk = sizeof(tmp);
    }
    if (!UAccess::copyin(tmp, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    IrqSave lock;
    if (!tx_bytes(tmp, chunk)) {
      return kerr_t<int64_t>(KError::Again);
    }
    done += chunk;
  }
  return static_cast<int64_t>(len);
}

void ConsoleDev::write_kernel(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  IrqSave lock;
  (void)tx_bytes(data, len);
}

void ConsoleDev::queue_input(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  IrqSave lock;
  for (size_t i = 0; i < len; i++) {
    push_byte(data[i]);
  }
  try_complete_reader();
  wake_pollers();
}

void ConsoleDev::drain_rx() {
  IrqSave lock;
  drain_rx_ring();
  sw_head_ = 0;
  sw_tail_ = 0;
  sw_used_ = 0;
}

uint16_t ConsoleDev::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  const ConsoleTermBits bits = console_term_bits();
  const size_t need = tty_poll_need(bits.canon, bits.vmin, bits.vtime);
  if ((events & DAVEOS_POLLIN) != 0 && sw_used_ >= need) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}

void ConsoleDev::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void ConsoleDev::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

}  // namespace

namespace VirtioConsole {

bool probe() {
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
    if (mmio_read(mmio, REG_DEVICE_ID) != VIRTIO_DEV_CONSOLE) {
      continue;
    }
    if (!g_con.init(va, i)) {
      printf("virtio-console: found device but init failed\n");
      continue;
    }
    uint16_t rows = 0;
    uint16_t cols = 0;
    g_con.get_winsize(&rows, &cols);
    printf("virtio-console: mmio ok (%ux%u)\n", (unsigned)cols, (unsigned)rows);
    uart.flush_early_to_virtio();
    return true;
  }
  return false;
}

bool ready() { return g_con.is_ready(); }

void winsize(uint16_t* rows, uint16_t* cols) { g_con.get_winsize(rows, cols); }

void set_winsize(uint16_t rows, uint16_t cols) { g_con.set_winsize(rows, cols); }

KResult<int64_t> read(uintptr_t user_buf, size_t len) {
  return g_con.read(user_buf, len);
}

KResult<int64_t> write(uintptr_t user_buf, size_t len) {
  return g_con.write(user_buf, len);
}

void write_kernel(const char* data, size_t len) { g_con.write_kernel(data, len); }

void queue_input(const char* data, size_t len) { g_con.queue_input(data, len); }

void drain_rx() { g_con.drain_rx(); }

void recheck_reader() { g_con.recheck_reader(); }

void on_vtime() { g_con.on_vtime(); }

uint16_t poll(uint16_t events) { return g_con.poll(events); }

void poll_subscribe(PollWaiter& w) { g_con.poll_subscribe(w); }

void poll_unsubscribe(PollWaiter& w) { g_con.poll_unsubscribe(w); }

}  // namespace VirtioConsole
