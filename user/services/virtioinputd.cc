// QEMU virtio-input: one event queue and IRQ per keyboard, mouse or tablet.
// The kernel owns the event0 stream; this process owns the virtqueues, key
// translation and repeat timers for one generation of the input service.
#include "nic_hw.h"
#include "kernel/dev/hid_text.h"
#include "kernel/dev/input_abi.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

namespace {
using namespace daveos::service;
using namespace daveos::service::nic;

constexpr unsigned kDevices = 4;  // HwGrantSet::kMaxIrqs
constexpr uint16_t kDepth = 64;
constexpr uint32_t kMagic = 0x74726976, kInput = 18;
constexpr uint32_t kFeatures = 0x10, kFeaturesSel = 0x14;
constexpr uint32_t kDriverFeatures = 0x20, kDriverFeaturesSel = 0x24;
constexpr uint32_t kQueueSel = 0x30, kQueueMax = 0x34, kQueueNum = 0x38;
constexpr uint32_t kReady = 0x44, kNotify = 0x50, kIsr = 0x60, kAck = 0x64;
constexpr uint32_t kStatus = 0x70, kDesc = 0x80, kAvail = 0x90, kUsed = 0xa0;
constexpr uint32_t kConfig = 0x100;
constexpr uint32_t kDriver = 1 | 2, kFeaturesOk = kDriver | 8, kDriverOk = kFeaturesOk | 4;

struct Event {
  uint16_t type, code;
  int32_t value;
};
struct Descriptor {
  uint64_t addr;
  uint32_t len;
  uint16_t flags, next;
};
struct Completion {
  uint32_t id, len;
};
struct Queue {
  Descriptor desc[kDepth];
  struct {
    uint16_t flags, idx, ring[kDepth];
  } avail;
  // Never clean a dirty driver-owned line over device-written data.
  alignas(128) struct Used {
    uint16_t flags, idx;
    Completion ring[kDepth];
  } used;
  Event events[kDepth];
};
static_assert(sizeof(Event) == 8 && sizeof(Queue) <= 4096);

volatile sig_atomic_t stop = 0;
void on_term(int) { stop = 1; }

uint64_t now_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Linux EV_KEY codes are not HID usages. Unsupported multimedia keys
// must not alias the translated character range of DaveOS event0.
uint8_t usage(uint16_t code) {
  static constexpr uint8_t map[] = {
      /*   0 */ 0, 41, 30, 31, 32, 33, 34, 35, 36, 37,
      /*  10 */ 38, 39, 45, 46, 42, 43, 20, 26, 8, 21,
      /*  20 */ 23, 28, 24, 12, 18, 19, 47, 48, 40, 224,
      /*  30 */ 4, 22, 7, 9, 10, 11, 13, 14, 15, 51,
      /*  40 */ 52, 53, 225, 49, 29, 27, 6, 25, 5, 17,
      /*  50 */ 16, 54, 55, 56, 229, 85, 226, 44, 57, 58,
      /*  60 */ 59, 60, 61, 62, 63, 64, 65, 66, 67, 83,
      /*  70 */ 71, 95, 96, 97, 86, 92, 93, 94, 87, 89,
      /*  80 */ 90, 91, 98, 99, 0, 0, 100, 68, 69, 0,
      /*  90 */ 0, 0, 0, 0, 0, 0, 88, 228, 84, 70,
      /* 100 */ 230, 0, 74, 82, 75, 80, 79, 77, 81, 78,
      /* 110 */ 73, 76, 0, 0, 0, 0, 0, 103, 0, 72,
      /* 120 */ 0, 0, 0, 0, 0, 227, 231, 101,
  };
  return code < sizeof(map) ? map[code] : 0;
}

// Merge simultaneous presses from multiple virtio devices. The kernel
// separately tracks the USB producer, including when this process exits.
uint8_t held[256]{};
uint8_t buttons[3]{};
uint8_t modifiers = 0;
uint8_t repeating = 0;
uint64_t next_repeat = 0;

bool send_event(uint16_t type, uint16_t code, int32_t value) {
  DaveosServiceInput msg{};
  msg.type = type;
  msg.code = code;
  msg.value = value;
  if (type == DAVEOS_EV_KEY && DAVEOS_KEY_IS_HID(code) && value)
    msg.text_len = HidText::translate(DAVEOS_KEY_HID_USAGE(code), modifiers, msg.text);
  return ioctl_cmd(kEndpointFd, DAVEOS_SERVICE_IOC_INPUT_EVENT, &msg);
}

bool key_event(uint8_t device, const Event& e) {
  // QEMU may send repeats. Use our own clock for the same cadence as USB.
  if (e.value != 0 && e.value != 1) return true;
  const bool button = e.code >= DAVEOS_BTN_LEFT && e.code <= DAVEOS_BTN_MIDDLE;
  const uint8_t key = usage(e.code);
  if (!button && !key) return true;
  auto& bits = button ? buttons[e.code - DAVEOS_BTN_LEFT] : held[key];
  const bool was = bits != 0;
  if (e.value) bits |= device;
  else bits &= ~device;
  if (was == (bits != 0)) return true;
  if (button) return send_event(e.type, e.code, e.value);
  if (key >= 224 && key <= 231) {
    const uint8_t mask = 1u << (key - 224);
    if (e.value) modifiers |= mask;
    else modifiers &= ~mask;
  } else if (e.value) {
    repeating = key;
    next_repeat = now_ms() + 400;
  } else if (repeating == key) {
    repeating = 0;
  }
  return send_event(e.type, DAVEOS_KEY_HID(key), e.value);
}

struct Axis {
  int32_t min = 0, max = 32767;
  int32_t scale(int32_t value) const {
    if (value <= min) return 0;
    if (value >= max) return 32767;
    return (int64_t(value) - min) * 32767 / (int64_t(max) - min);
  }
};

class Device {
 public:
  int irq = -1;

  bool start(uint32_t slot, uint8_t bit) {
    slot_ = slot;
    bit_ = bit;
    uint32_t v = 0;
    if (!wr(kStatus, 0) || !rd(kStatus, &v) || v != 0 ||
        !wr(kStatus, 1) || !wr(kStatus, kDriver) ||
        !wr(kFeaturesSel, 1) || !rd(kFeatures, &v) || !(v & 1) ||
        !wr(kDriverFeaturesSel, 0) || !wr(kDriverFeatures, 0) ||
        !wr(kDriverFeaturesSel, 1) || !wr(kDriverFeatures, 1) ||
        !wr(kStatus, kFeaturesOk) || !rd(kStatus, &v) || (v & 8) == 0)
      return false;
    if (!axis(0) || !axis(1) || !setup_queue(0) || !setup_queue(1) ||
        !irq_attach(kEndpointFd, slot_, &irq) ||
        !wr(kStatus, kDriverOk) || !wr(kNotify, 0)) return false;
    return true;
  }

  bool drain() {
    uint64_t count;
    uint32_t isr;
    if (read(irq, &count, sizeof(count)) != sizeof(count) ||
        !rd(kIsr, &isr) || (isr && !wr(kAck, isr))) return false;
    // Ack the device before sampling used.idx. A later completion raises
    // another level interrupt even if it arrives while the GIC is masked.
    dma_sync_for_cpu(&q_->used, sizeof(q_->used));
    const uint16_t end = __atomic_load_n(&q_->used.idx, __ATOMIC_ACQUIRE);
    const uint16_t n = static_cast<uint16_t>(end - used_);
    if (n > depth_) return false;
    uint64_t seen = 0;
    while (used_ != end) {
      const auto item = q_->used.ring[used_ % depth_];
      if (item.id >= depth_ || item.len != sizeof(Event) ||
          (seen & (1ull << item.id))) return false;
      seen |= 1ull << item.id;
      dma_sync_for_cpu(&q_->events[item.id], sizeof(Event));
      const Event e = q_->events[item.id];
      if (!dispatch(e)) return false;
      q_->avail.ring[used_ % depth_] = item.id;
      ++used_;
    }
    if (n) {
      dma_sync_for_device(q_->avail.ring, sizeof(q_->avail.ring));
      __atomic_store_n(&q_->avail.idx, static_cast<uint16_t>(depth_ + used_),
                       __ATOMIC_RELEASE);
      dma_sync_for_device(&q_->avail.idx, sizeof(q_->avail.idx));
      if (!wr(kNotify, 0)) return false;
    }
    return irq_ack(kEndpointFd, slot_);
  }

 private:
  bool dispatch(const Event& e) {
    if (e.type == DAVEOS_EV_KEY) return key_event(bit_, e);
    if (e.type == DAVEOS_EV_ABS && e.code <= DAVEOS_ABS_Y)
      return send_event(e.type, e.code, axes_[e.code].scale(e.value));
    if (e.type == DAVEOS_EV_REL &&
        (e.code <= DAVEOS_REL_Y || e.code == DAVEOS_REL_WHEEL))
      return send_event(e.type, e.code, e.value);
    return true;  // SYN and unsupported event classes
  }

  bool rd(uint32_t reg, uint32_t* v) { return rd32(kEndpointFd, slot_, reg, v); }
  bool wr(uint32_t reg, uint32_t v) { return wr32(kEndpointFd, slot_, reg, v); }

  bool axis(unsigned i) {
    // VIRTIO_INPUT_CFG_ABS_INFO: size zero on keyboards and relative mice.
    DaveosServiceMmioRw rw{slot_, kConfig, 1, 1, 0x12};
    if (!ioctl_cmd(kEndpointFd, DAVEOS_SERVICE_IOC_MMIO_RW, &rw)) return false;
    rw.offset = kConfig + 1;
    rw.value = i;
    if (!ioctl_cmd(kEndpointFd, DAVEOS_SERVICE_IOC_MMIO_RW, &rw)) return false;
    rw.offset = kConfig + 2;
    rw.is_write = 0;
    if (!ioctl_cmd(kEndpointFd, DAVEOS_SERVICE_IOC_MMIO_RW, &rw)) return false;
    if (!rw.value) return true;
    uint32_t lo, hi;
    if (rw.value < 8 || !rd(kConfig + 8, &lo) || !rd(kConfig + 12, &hi)) return false;
    axes_[i] = {static_cast<int32_t>(lo), static_cast<int32_t>(hi)};
    return axes_[i].min < axes_[i].max;
  }

  bool setup_queue(unsigned index) {
    uint32_t max, handle;
    void* page = nullptr;
    if (!wr(kQueueSel, index) || !rd(kQueueMax, &max) || max == 0 ||
        !dma_alloc(kEndpointFd, 4096, &handle, &page)) return false;
    auto* q = static_cast<Queue*>(page);
    std::memset(q, 0, sizeof(*q));
    uint16_t depth = kDepth;
    while (depth > max) depth /= 2;
    // Queue 1 accepts LED updates; leave it empty. Queue 0 always has
    // a writable eight-byte event buffer per descriptor.
    if (index == 0) {
      q_ = q;
      depth_ = depth;
      for (uint16_t i = 0; i < depth; ++i) {
        if (!dma_addr(kEndpointFd, DAVEOS_NIC_ADDR_SRC_DMA, handle,
                      offsetof(Queue, events) + i * sizeof(Event),
                      DAVEOS_NIC_ADDR_DST_DMA, handle, i * sizeof(Descriptor)))
          return false;
        q->desc[i].len = sizeof(Event);
        q->desc[i].flags = 2;  // VIRTQ_DESC_F_WRITE
        q->avail.ring[i] = i;
      }
      q->avail.idx = depth;
    }
    dma_sync_for_device(q, sizeof(*q));
    auto address = [&](uint32_t reg, uint32_t offset) {
      return dma_addr(kEndpointFd, DAVEOS_NIC_ADDR_SRC_DMA, handle, offset,
                      DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg) &&
             dma_addr(kEndpointFd, DAVEOS_NIC_ADDR_SRC_DMA, handle, offset,
                      DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg + 4, 32);
    };
    return wr(kQueueNum, depth) && address(kDesc, offsetof(Queue, desc)) &&
           address(kAvail, offsetof(Queue, avail)) && address(kUsed, offsetof(Queue, used)) &&
           wr(kReady, 1);
  }

  uint32_t slot_ = 0;
  uint8_t bit_ = 0;
  Queue* q_ = nullptr;
  uint16_t depth_ = 0, used_ = 0;
  Axis axes_[2]{};
};

}  // namespace

int main() {
  struct sigaction sa{};
  sa.sa_handler = on_term;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  Endpoint ep(kEndpointFd);
  if (!ep.ok()) return 1;
  // The endpoint revokes all IRQs, resets every programmed slot, then
  // reclaims DMA on normal exit, partial initialization or SIGKILL.
  Device devices[kDevices];
  pollfd fds[1 + kDevices] = {{kEndpointFd, 0, 0}};
  unsigned count = 0;
  for (uint32_t slot = 0; slot < 32 && count < kDevices; ++slot) {
    uint32_t id, magic, version;
    if (!rd32(kEndpointFd, slot, 8, &id) || id != kInput ||
        !rd32(kEndpointFd, slot, 0, &magic) || magic != kMagic ||
        !rd32(kEndpointFd, slot, 4, &version) || version != 2) continue;
    if (!devices[count].start(slot, 1u << count)) {
      std::fprintf(stderr, "virtioinputd: slot %u setup failed (%d)\n", slot, errno);
      return 1;
    }
    fds[count + 1] = {devices[count].irq, POLLIN, 0};
    ++count;
  }
  std::fprintf(stderr, "virtioinputd: %u devices ready\n", count);
  notify_ready();  // A headless boot needs no device.
  while (!stop) {
    const uint64_t now = now_ms();
    const int timeout = !repeating ? -1 : now >= next_repeat ? 0 : int(next_repeat - now);
    if (poll(fds, count + 1, timeout) < 0) {
      if (errno == EINTR) continue;
      return 1;
    }
    if (fds[0].revents || stop) break;
    for (unsigned i = 0; i < count; ++i) {
      const auto events = fds[i + 1].revents;
      if (events && (!(events & POLLIN) || !devices[i].drain())) return 1;
    }
    if (repeating && now_ms() >= next_repeat) {
      if (!send_event(DAVEOS_EV_KEY, DAVEOS_KEY_HID(repeating), 2)) return 1;
      next_repeat = now_ms() + 40;
    }
  }
  return 0;
}
