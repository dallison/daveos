/* ramfbd owns the surface and mode policy. The kernel keeps the actual
 * QEMU or HDMI0 scanout and its control registers private. */
#include "service_ramfb.h"

#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "dev_registry.h"
#include "hdmi_scanout.h"
#include "irqsave.h"
#include "kmod_api.h"
#include "modules/hdmi/fb_abi.h"
#include "mutex.h"
#include "poll.h"
#include "pmm.h"
#if DAVEOS_CONFIG_SERVICES
#include "subspace/service_endpoint.h"
#endif
#include "thread.h"
#include "uaccess.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>

#if BOARD_VIRTIO_MMIO_COUNT > 0 || (defined(DAVEOS_BOARD_RPI4) && DAVEOS_CONFIG_SERVICES && !DAVEOS_CONFIG_SAFETY)
namespace {

Mutex g_device_lock;
DaveosRamfbConfig g_mode;

bool valid(const DaveosRamfbConfig& mode) {
  return mode.width && mode.height && mode.width <= DAVEOS_RAMFB_MAX_WIDTH &&
         mode.height <= DAVEOS_RAMFB_MAX_HEIGHT && mode.stride >= mode.width * 4u &&
         mode.stride <= DAVEOS_RAMFB_MAX_WIDTH * 4u && !(mode.stride & 3u);
}

#ifdef DAVEOS_BOARD_RPI4
constinit HdmiScanout g_hdmi;
bool g_panel_probed;
bool g_live;
#else
constexpr size_t kCapacity =
    DAVEOS_RAMFB_MAX_WIDTH * 4u * DAVEOS_RAMFB_MAX_HEIGHT;
static_assert(kCapacity % PAGE_SIZE == 0);

/* A new fw_cfg write does not fence the host's previous DisplaySurface.
 * Keep one bounded, boot-lifetime allocation and reuse its address, even
 * after a daemon crash or a DMA timeout. Headless boots allocate nothing. */
uint8_t* g_scanout;
uint16_t g_selector;

constexpr uintptr_t kDmaReg = 0x09020000u + 0x10;
constexpr uint32_t kSelect = 8, kRead = 2, kWrite = 16;
constexpr uint32_t kFileDir = 0x19;
constexpr uint32_t kConfigBytes = 28;
alignas(64) uint32_t g_desc[16];
alignas(64) uint32_t g_scratch[2048];
bool g_dma_stalled;

uint32_t swap32(uint32_t v) {
  return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* RAMFBCfg and the descriptor are big-endian, as is the MMIO doorbell.
 * Scratch and descriptor are on separate cache lines in the kernel image. */
bool transfer(uint32_t selector, uint32_t direction, uint32_t bytes) {
  if (g_dma_stalled || bytes > sizeof(g_scratch)) return false;
  const uintptr_t buf = reinterpret_cast<uintptr_t>(g_scratch);
  const uintptr_t desc = reinterpret_cast<uintptr_t>(g_desc);
  const uintptr_t pa = virt_to_phys(desc);
  g_desc[0] = swap32((selector << 16) | kSelect | direction);
  g_desc[1] = swap32(bytes);
  g_desc[2] = swap32(static_cast<uint32_t>(virt_to_phys(buf) >> 32));
  g_desc[3] = swap32(static_cast<uint32_t>(virt_to_phys(buf)));
  cpu_dcache_clean_range(buf, bytes);
  cpu_dcache_clean_range(desc, 16);
  cpu_dma_barrier();
  auto* reg = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kDmaReg));
  reg[0] = swap32(static_cast<uint32_t>(pa >> 32));
  cpu_memory_barrier();
  reg[1] = swap32(static_cast<uint32_t>(pa));
  cpu_dma_barrier();
  for (uint32_t i = 0; i < 1000000; ++i) {
    cpu_dcache_invalidate_range(desc, 16);
    const uint32_t status = swap32(g_desc[0]);
    if ((status & 1u) != 0) return false;
    if (status == 0) {
      if (direction == kRead) cpu_dcache_invalidate_range(buf, bytes);
      return true;
    }
  }
  g_dma_stalled = true;  // Never reuse a possibly outstanding descriptor.
  return false;
}

uint16_t probe() {
  if (!transfer(0, kRead, 4) || std::memcmp(g_scratch, "QEMU", 4) != 0 ||
      !transfer(kFileDir, kRead, 4)) {
    return 0;
  }
  const uint32_t files = swap32(g_scratch[0]);
  if (files > (sizeof(g_scratch) - 4) / 64 ||
      !transfer(kFileDir, kRead, 4 + files * 64)) {
    return 0;
  }
  for (uint32_t i = 0; i < files; ++i) {
    const uint32_t* entry = g_scratch + 1 + i * 16;
    if (swap32(entry[0]) == kConfigBytes &&
        std::memcmp(entry + 2, "etc/ramfb", sizeof("etc/ramfb")) == 0) {
      return static_cast<uint16_t>(swap32(entry[1]) >> 16);
    }
  }
  return 0;
}

KResult<int64_t> configure(const DaveosRamfbConfig& mode) {
  if (!valid(mode)) return kerr_t<int64_t>(KError::Inval);
  if (g_selector != 0) {
    if (g_dma_stalled) return kerr_t<int64_t>(KError::Io);
    if (!g_scanout) {
      auto mem = pmm.alloc_contiguous(kCapacity / PAGE_SIZE, PageUse::Dma);
      if (!mem) return kerr_t<int64_t>(mem.error());
      g_scanout = static_cast<uint8_t*>(*mem);
      std::memset(g_scanout, 0, kCapacity);
      cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(g_scanout), kCapacity);
    }
    const uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(g_scanout));
    g_scratch[0] = swap32(static_cast<uint32_t>(pa >> 32));
    g_scratch[1] = swap32(static_cast<uint32_t>(pa));
    g_scratch[2] = swap32(0x34325258u);  // DRM_FORMAT_XRGB8888
    g_scratch[3] = 0;
    g_scratch[4] = swap32(mode.width);
    g_scratch[5] = swap32(mode.height);
    g_scratch[6] = swap32(mode.stride);
    if (!transfer(g_selector, kWrite, kConfigBytes)) {
      return kerr_t<int64_t>(KError::Io);
    }
  }
  g_mode = mode;
  return int64_t{0};
}
#endif

}  // namespace
#endif

/* Keep the same DMA lifetime guarantees in the non-service and safety
 * configurations, including when hdmi.ko is unloaded and loaded again. */
extern "C" int daveos_ramfb_mode(uint32_t width, uint32_t height,
                                  uint32_t stride, void** scanout) {
#if BOARD_VIRTIO_MMIO_COUNT > 0
#if DAVEOS_CONFIG_SERVICES && !DAVEOS_CONFIG_SAFETY
  return -1;
#else
  MutexGuard lock(g_device_lock);
  if (!g_selector) g_selector = probe();
  if (!g_selector || !configure({width, height, stride})) return 0;
  *scanout = g_scanout;
  return 1;
#endif
#else
  return 0;
#endif
}

#if DAVEOS_CONFIG_SERVICES
#if (BOARD_VIRTIO_MMIO_COUNT > 0 || defined(DAVEOS_BOARD_RPI4)) && !DAVEOS_CONFIG_SAFETY
namespace {
using davesvc::phaser::ServiceReply;
using davesvc::phaser::ServiceRequest;
constexpr uint32_t kRdev = DAVEOS_FB_RDEV(0);

/* Protected by g_device_lock, never held while calling ramfbd. The shutdown
 * hook clears the non-owning identity before the endpoint dies. */
ServiceEndpoint* g_owner;
bool g_announced;
uint64_t g_next_object;

uint32_t size_of(const DaveosRamfbConfig& mode) {
  return mode.stride * mode.height;
}

KResult<int64_t> upload(const DaveosRamfbUpload& part) {
  const uint32_t size = size_of(g_mode);
  if (part.offset >= size || part.bytes > size - part.offset) {
    return kerr_t<int64_t>(KError::Inval);
  }
#ifdef DAVEOS_BOARD_RPI4
  if (!g_live) return kerr_t<int64_t>(KError::Inval);
  return g_hdmi.upload(g_mode, part);
#else
  if (!g_selector || !g_scanout) return kerr_t<int64_t>(KError::Inval);
  uint8_t* dst = g_scanout + part.offset;
  if (!UAccess::copyin(dst, part.src, part.bytes)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), part.bytes);
  return int64_t{0};
#endif
}

KResult<int64_t> upload_rect(const DaveosRamfbUploadRect& rect) {
  if (!rect.width || !rect.height || rect.x >= g_mode.width ||
      rect.y >= g_mode.height || rect.width > g_mode.width - rect.x ||
      rect.height > g_mode.height - rect.y) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const size_t row_bytes = static_cast<size_t>(rect.width) * 4u;
  if (rect.src_stride < row_bytes) return kerr_t<int64_t>(KError::Inval);
  const size_t span =
      static_cast<size_t>(rect.height - 1u) * rect.src_stride + row_bytes;
  if (rect.src > UINTPTR_MAX - span) return kerr_t<int64_t>(KError::Inval);
#ifdef DAVEOS_BOARD_RPI4
  if (!g_live) return kerr_t<int64_t>(KError::Inval);
  return g_hdmi.upload_rect(g_mode, rect);
#else
  if (!g_selector || !g_scanout) return kerr_t<int64_t>(KError::Inval);
  if (rect.x == 0 && row_bytes == g_mode.stride &&
      rect.src_stride == g_mode.stride) {
    const size_t total = static_cast<size_t>(g_mode.stride) * rect.height;
    uint8_t* dst = g_scanout + static_cast<size_t>(rect.y) * g_mode.stride;
    if (!UAccess::copyin(dst, rect.src, total)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), total);
    return int64_t{0};
  }
  const size_t x_off = static_cast<size_t>(rect.x) * 4u;
  for (uint32_t row = 0; row < rect.height; ++row) {
    uint8_t* dst =
        g_scanout + static_cast<size_t>(rect.y + row) * g_mode.stride + x_off;
    const uintptr_t src =
        rect.src + static_cast<size_t>(row) * rect.src_stride;
    if (!UAccess::copyin(dst, src, row_bytes)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), row_bytes);
  }
  return int64_t{0};
#endif
}

struct Command {
  uint32_t op;
  uint64_t offset = 0;
  uint32_t size = 0;
  uint32_t x = 0, y = 0, width = 0, height = 0;
};

void encode(const void* in, ServiceRequest& msg) {
  const auto& c = *static_cast<const Command*>(in);
  auto* io = msg.mutable_driver_io();
  io->set_op(c.op);
  io->set_offset(c.offset);
  io->set_size(c.size);
  if (c.op == DAVEOS_FBIOBLIT || c.op == DAVEOS_FBIOPRESENT) {
    io->set_arg0(c.x);
    io->set_arg1(c.y);
    io->set_arg2(c.width);
    io->set_arg3(c.height);
  }
}

constinit const ServiceIoctl kCommand{0, sizeof(Command), 0, encode, nullptr};
constinit const ServiceIoctl kData{
    0, sizeof(Command), 0, encode,
    [](const ServiceReply& msg, void*) { return msg.body_case() == 0; }};

KResult<int64_t> finish(KResult<int64_t> sent) {
  if (!kis_block(sent)) return sent;
  const int64_t rc = thread_wait_io();
  if (rc >= 0) return rc;
  switch (-rc) {
    case DAVEOS_EINVAL: return kerr_t<int64_t>(KError::Inval);
    case DAVEOS_EFAULT: return kerr_t<int64_t>(KError::Fault);
    case DAVEOS_ENOMEM: return kerr_t<int64_t>(KError::Nomem);
    case DAVEOS_ENOTSUP: return kerr_t<int64_t>(KError::Notsup);
    case DAVEOS_EINTR: return kerr_t<int64_t>(KError::Intr);
    case DAVEOS_ETIMEDOUT: return kerr_t<int64_t>(KError::TimedOut);
    default: return kerr_t<int64_t>(KError::Io);
  }
}

/* Serialize multi-slot calls against SET_MODE and dup'd file positions.
 * The driver and its shutdown hook never take this lock. */
Mutex g_clients;

class Framebuffer final : public LoadedDevice {
 public:
  Framebuffer(KRefPtr<ServiceEndpoint> ep, int flags)
      : LoadedDevice(kRdev, "fb0", flags), ep_(std::move(ep)) {}

  ~Framebuffer() override {
    if (object_) ep_->release(object_.release());
  }

  KResult<std::unique_ptr<LoadedDevice>> open(int flags) const override {
    if (ep_->dead()) return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nxio);
    std::unique_ptr<Framebuffer> file(new (std::nothrow) Framebuffer(ep_, flags));
    if (!file) return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    auto obj = ep_->add_object(++g_next_object);
    if (!obj) return kerr_t<std::unique_ptr<LoadedDevice>>(obj.error());
    file->object_ = std::move(*obj);
    return std::unique_ptr<LoadedDevice>(std::move(file));
  }

  bool seekable() const override { return true; }

  uint16_t poll(uint16_t) const override {
    return ep_->dead() ? DAVEOS_POLLHUP : 0;
  }

  void poll_subscribe(PollWaiter& w) override {
    IrqSave irq;
    object_->pollers.add(&w);
  }

  void poll_unsubscribe(PollWaiter& w) override {
    IrqSave irq;
    object_->pollers.remove(&w);
  }

  KResult<int64_t> seek(int64_t offset, int whence) override {
    PollWaitScope unwind;
    MutexGuard lock(g_clients);
    auto mode = current_mode();
    if (!mode) return kerr_t<int64_t>(mode.error());
    int64_t base = 0;
    if (whence == 1) {
      base = pos_;
    } else if (whence == 2) {
      base = size_of(*mode);
    } else if (whence != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (offset < -base || offset > INT64_MAX - base) {
      return kerr_t<int64_t>(KError::Inval);
    }
    pos_ = base + offset;
    return pos_;
  }

  KResult<int64_t> read(uintptr_t buf, size_t len) override {
    return io(buf, len, false);
  }
  KResult<int64_t> write(uintptr_t buf, size_t len) override {
    return io(buf, len, true);
  }

  KResult<int64_t> ioctl(unsigned long req, uintptr_t arg) override {
    PollWaitScope unwind;
    MutexGuard lock(g_clients);
    auto mode = current_mode();
    if (!mode) return kerr_t<int64_t>(mode.error());
    Command cmd{static_cast<uint32_t>(req)};
    if (req == DAVEOS_FBIOGET_INFO) {
      DaveosFbInfo info{};
      auto n = finish(ep_->submit_kernel(object_->id, kData, &cmd, nullptr,
                                         nullptr, 0, 0, sizeof(info), &info));
      if (!n) return n;
      if (*n != sizeof(info) || info.width != mode->width ||
          info.height != mode->height || info.stride != mode->stride ||
          info.size != size_of(*mode) || info.bpp != 32) {
        return kerr_t<int64_t>(KError::Io);
      }
      if (!UAccess::copyout(arg, &info, sizeof(info))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_FBIOSET_MODE || req == DAVEOS_FBIOFILL) {
      cmd.size = req == DAVEOS_FBIOSET_MODE ? sizeof(DaveosFbMode)
                                            : sizeof(DaveosFbFill);
      return send(cmd, arg);
    }
    if (req == DAVEOS_FBIOBLIT) {
      DaveosFbBlit b{};
      if (!UAccess::copyin(&b, arg, sizeof(b))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return blit(b, *mode);
    }
    if (req == DAVEOS_FBIOGET_SHM) {
      DaveosFbShm shm{};
      auto n = finish(ep_->submit_kernel(object_->id, kData, &cmd, nullptr,
                                         nullptr, 0, 0, sizeof(shm), &shm));
      if (!n) return n;
      if (*n != sizeof(shm) || shm.size != size_of(*mode) ||
          shm.name[0] != '/' ||
          std::memchr(shm.name, '\0', sizeof(shm.name)) == nullptr) {
        return kerr_t<int64_t>(KError::Io);
      }
      if (!UAccess::copyout(arg, &shm, sizeof(shm))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_FBIOPRESENT) {
      DaveosFbPresent p{};
      if (!UAccess::copyin(&p, arg, sizeof(p))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (p.width <= 0 || p.height <= 0) return int64_t{0};
      const int64_t x = std::max<int64_t>(0, p.x);
      const int64_t y = std::max<int64_t>(0, p.y);
      const int64_t right = std::min<int64_t>(mode->width, int64_t{p.x} + p.width);
      const int64_t bottom = std::min<int64_t>(mode->height, int64_t{p.y} + p.height);
      if (right <= x || bottom <= y) return int64_t{0};
      Command present{DAVEOS_FBIOPRESENT, 0, 0,
                      static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                      static_cast<uint32_t>(right - x),
                      static_cast<uint32_t>(bottom - y)};
      return finish(ep_->submit_kernel(object_->id, kCommand, &present, nullptr,
                                       nullptr, 0));
    }
    return kerr_t<int64_t>(KError::Notsup);
  }

 private:
  KResult<DaveosRamfbConfig> current_mode() const {
    MutexGuard lock(g_device_lock);
    if (ep_->dead() || g_owner != ep_.get() || !g_announced) {
      return kerr_t<DaveosRamfbConfig>(KError::Io);
    }
    return g_mode;
  }

  size_t max_payload() const {
    return ep_->message_max() - DAVEOS_SERVICE_PAYLOAD_OFFSET;
  }

  KResult<int64_t> send(const Command& cmd, uintptr_t src) {
    return finish(ep_->submit_user_payload(object_->id, kCommand, &cmd,
                                            nullptr, src, cmd.size));
  }

  KResult<int64_t> io(uintptr_t buf, size_t len, bool writing) {
    PollWaitScope unwind;
    MutexGuard lock(g_clients);
    auto mode = current_mode();
    if (!mode) return kerr_t<int64_t>(mode.error());
    const int64_t end = size_of(*mode);
    if (pos_ >= end) return int64_t{0};
    len = std::min(len, static_cast<size_t>(end - pos_));
    size_t done = 0;
    while (done < len) {
      const auto n = static_cast<uint32_t>(std::min(len - done, max_payload()));
      Command cmd{writing ? DAVEOS_RAMFB_WRITE : DAVEOS_RAMFB_READ,
                  static_cast<uint64_t>(pos_), n};
      auto rc = writing ? send(cmd, buf + done)
                        : finish(ep_->submit_kernel(object_->id, kData, &cmd,
                                                     nullptr, nullptr, 0,
                                                     buf + done, n));
      if (!rc) {
        if (!done) return rc;
        break;
      }
      const size_t got = writing ? n : static_cast<size_t>(*rc);
      pos_ += got;
      done += got;
      if (got < n) break;
    }
    return static_cast<int64_t>(done);
  }

  /* Clip before copying from EL0. Never send row padding or pixels outside
   * the requested rectangle to the service. Full-width bands go straight
   * from the caller into Subspace, without a kernel staging allocation. */
  KResult<int64_t> blit(const DaveosFbBlit& b, const DaveosRamfbConfig& mode) {
    if (b.width <= 0 || b.height <= 0) return int64_t{0};
    if (!b.src || !b.src_stride) return kerr_t<int64_t>(KError::Inval);
    const int64_t x = std::max<int64_t>(0, b.x);
    const int64_t y = std::max<int64_t>(0, b.y);
    const int64_t right = std::min<int64_t>(mode.width, int64_t{b.x} + b.width);
    const int64_t bottom = std::min<int64_t>(mode.height, int64_t{b.y} + b.height);
    if (right <= x || bottom <= y) return int64_t{0};
    const size_t row = (right - x) * 4;
    const size_t skip = (x - b.x) * 4;
    if (skip + row > b.src_stride) return kerr_t<int64_t>(KError::Inval);
    const size_t last = static_cast<size_t>(bottom - 1 - b.y) * b.src_stride +
                        skip + row;
    if (b.src > UINTPTR_MAX - last) return kerr_t<int64_t>(KError::Fault);
    const size_t rows = std::min<size_t>(bottom - y, max_payload() / row);
    if (!rows) return kerr_t<int64_t>(KError::Inval);
    std::unique_ptr<uint8_t[]> packed;
    if (row != b.src_stride && rows > 1) {
      packed.reset(new (std::nothrow) uint8_t[rows * row]);
      if (!packed) return kerr_t<int64_t>(KError::Nomem);
    }
    for (int64_t top = y; top < bottom;) {
      const size_t count = std::min<size_t>(bottom - top, rows);
      const uintptr_t src = b.src + (top - b.y) * b.src_stride + skip;
      Command cmd{DAVEOS_FBIOBLIT, 0, static_cast<uint32_t>(count * row),
                  static_cast<uint32_t>(x), static_cast<uint32_t>(top),
                  static_cast<uint32_t>(right - x), static_cast<uint32_t>(count)};
      if (packed) {
        for (size_t i = 0; i < count; ++i) {
          if (!UAccess::copyin(packed.get() + i * row, src + i * b.src_stride,
                               row)) {
            return kerr_t<int64_t>(KError::Fault);
          }
        }
        auto rc = finish(ep_->submit_kernel(object_->id, kCommand, &cmd, nullptr,
                                             packed.get(), cmd.size));
        if (!rc) return rc;
      } else if (auto rc = send(cmd, src); !rc) {
        return rc;
      }
      top += count;
    }
    return int64_t{0};
  }

  KRefPtr<ServiceEndpoint> ep_;
  std::unique_ptr<ServiceObject> object_;
  int64_t pos_ = 0;
};

void shutdown(ServiceEndpoint* ep) {
  MutexGuard lock(g_device_lock);
  if (ep != g_owner) return;
  if (g_announced) DevRegistry::remove(kRdev);
  g_announced = false;
  g_owner = nullptr;
  g_mode = {};
#ifdef DAVEOS_BOARD_RPI4
  g_panel_probed = false;
  g_live = false;
#endif
}

KResult<int64_t> announce(ServiceEndpoint& ep) {
  if (g_announced) return kerr_t<int64_t>(KError::Busy);
  if (!g_mode.width) return kerr_t<int64_t>(KError::Inval);
  std::unique_ptr<LoadedDevice> proto(
      new (std::nothrow) Framebuffer(KRefPtr<ServiceEndpoint>::share(&ep), 0));
  if (!proto) return kerr_t<int64_t>(KError::Nomem);
  if (auto st = DevRegistry::add(std::move(proto)); !st) {
    return kerr_t<int64_t>(st.error());
  }
  g_announced = true;
  const int mk = daveos_mknod_chr("/dev/fb0", kRdev, 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    DevRegistry::remove(kRdev);
    g_announced = false;
    return kerr_t<int64_t>(KError::Io);
  }
  return int64_t{0};
}

}  // namespace
#endif

KResult<int64_t> service_ramfb_ioctl(ServiceEndpoint& ep, unsigned long req,
                                      uintptr_t arg) {
#if (BOARD_VIRTIO_MMIO_COUNT > 0 || defined(DAVEOS_BOARD_RPI4)) && !DAVEOS_CONFIG_SAFETY
  PollWaitScope unwind;
  MutexGuard lock(g_device_lock);
  if (ep.dead()) return kerr_t<int64_t>(KError::Io);
  if (req == DAVEOS_SERVICE_IOC_RAMFB_PROBE) {
#ifndef DAVEOS_BOARD_RPI4
    if (!Cmdline::value("daveos.hdmi")) return int64_t{DAVEOS_RAMFB_HEADLESS};
#endif
    if (ep.pipe() || ep.message_max() <
                         DAVEOS_SERVICE_PAYLOAD_OFFSET + DAVEOS_RAMFB_MAX_WIDTH * 4u) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (g_owner && g_owner != &ep) return kerr_t<int64_t>(KError::Busy);
    if (!g_owner) {
      ep.set_driver_shutdown_hook(shutdown);
      if (ep.dead()) return kerr_t<int64_t>(KError::Io);
      g_owner = &ep;
    }
#ifdef DAVEOS_BOARD_RPI4
    return int64_t{DAVEOS_RAMFB_HDMI};
#else
    if (!g_selector) g_selector = probe();
    return int64_t{g_selector ? DAVEOS_RAMFB_SCANOUT : DAVEOS_RAMFB_MEMORY};
#endif
  }
  if (g_owner != &ep) return kerr_t<int64_t>(KError::Perm);
#ifdef DAVEOS_BOARD_RPI4
  if (req == DAVEOS_SERVICE_IOC_HDMI_PANEL) {
    if (g_panel_probed) return kerr_t<int64_t>(KError::Busy);
    DaveosHdmiPanel panel{};
    const bool online = g_hdmi.panel(panel);
    if (!UAccess::copyout(arg, &panel, sizeof(panel))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    g_panel_probed = true;
    return int64_t{online};
  }
#endif
  if (req == DAVEOS_SERVICE_IOC_RAMFB_CONFIGURE) {
    DaveosRamfbConfig mode{};
    if (!UAccess::copyin(&mode, arg, sizeof(mode))) {
      return kerr_t<int64_t>(KError::Fault);
    }
#ifdef DAVEOS_BOARD_RPI4
    if (!g_panel_probed || !valid(mode)) return kerr_t<int64_t>(KError::Inval);
    auto result = g_hdmi.configure(mode, g_announced);
    if (result) {
      g_mode = mode;
      g_live = *result == DAVEOS_RAMFB_SCANOUT;
    }
    return result;
#else
    return configure(mode);
#endif
  }
  if (req == DAVEOS_SERVICE_IOC_RAMFB_UPLOAD) {
    DaveosRamfbUpload part{};
    if (!UAccess::copyin(&part, arg, sizeof(part))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return upload(part);
  }
  if (req == DAVEOS_SERVICE_IOC_RAMFB_UPLOAD_RECT) {
    DaveosRamfbUploadRect rect{};
    if (!UAccess::copyin(&rect, arg, sizeof(rect))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return upload_rect(rect);
  }
  if (req == DAVEOS_SERVICE_IOC_RAMFB_ANNOUNCE) return announce(ep);
#else
  (void)ep;
  (void)req;
  (void)arg;
#endif
  return kerr_t<int64_t>(KError::Notsup);
}

#endif  // DAVEOS_CONFIG_SERVICES
