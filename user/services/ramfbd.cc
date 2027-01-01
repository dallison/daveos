/* The surface lives here, even without a display. Only changed bytes go
 * to the kernel's QEMU ramfb or BCM2711 HDMI0 scanout. */
#include "fb_abi.h"
#include "hdmi_mode.h"
#include "service.h"
#include "service_ramfb_abi.h"

#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Request;

int control(int fd, unsigned long op, const void* arg = nullptr) {
  return static_cast<int>(syscall(SYS_ioctl, fd, op, arg));  // raw -errno
}

class Surface {
 public:
  Surface() = default;
  ~Surface() { reset(); }
  Surface(Surface&& other) noexcept
      : data_(other.data_),
        size_(other.size_),
        heap_(std::move(other.heap_)),
        is_shm_(other.is_shm_) {
    memcpy(shm_name_, other.shm_name_, sizeof(shm_name_));
    other.data_ = nullptr;
    other.size_ = 0;
    other.is_shm_ = false;
    other.shm_name_[0] = '\0';
  }
  Surface& operator=(Surface&& other) noexcept {
    if (this != &other) {
      reset();
      data_ = other.data_;
      size_ = other.size_;
      heap_ = std::move(other.heap_);
      is_shm_ = other.is_shm_;
      memcpy(shm_name_, other.shm_name_, sizeof(shm_name_));
      other.data_ = nullptr;
      other.size_ = 0;
      other.is_shm_ = false;
      other.shm_name_[0] = '\0';
    }
    return *this;
  }
  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;

  bool allocate(uint32_t bytes, uint32_t gen) {
    reset();
    char name[64]{};
    snprintf(name, sizeof(name), "/daveos-fb0-%u-%u",
             static_cast<unsigned>(getpid()), gen);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd >= 0) {
      void* p = nullptr;
      if (ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
        p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      }
      close(fd);
      if (p != nullptr && p != MAP_FAILED) {
        memset(p, 0, bytes);
        data_ = static_cast<uint8_t*>(p);
        size_ = bytes;
        is_shm_ = true;
        memcpy(shm_name_, name, sizeof(shm_name_));
        return true;
      }
      shm_unlink(name);
    }
    std::unique_ptr<uint8_t[]> fresh(new (std::nothrow) uint8_t[bytes]());
    if (!fresh) return false;
    data_ = fresh.get();
    size_ = bytes;
    heap_ = std::move(fresh);
    return true;
  }

  void reset() {
    if (is_shm_) {
      if (data_) munmap(data_, size_);
      if (shm_name_[0]) shm_unlink(shm_name_);
      is_shm_ = false;
      shm_name_[0] = '\0';
    }
    heap_.reset();
    data_ = nullptr;
    size_ = 0;
  }

  explicit operator bool() const { return data_ != nullptr; }
  uint8_t* get() const { return data_; }
  bool is_shm() const { return is_shm_; }
  const char* shm_name() const { return shm_name_; }

 private:
  uint8_t* data_ = nullptr;
  uint32_t size_ = 0;
  std::unique_ptr<uint8_t[]> heap_;
  bool is_shm_ = false;
  char shm_name_[64]{};
};

class Framebuffer {
 public:
  explicit Framebuffer(Endpoint& ep) : ep_(ep) {}

  int start() {
    const int kind = control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_PROBE);
    if (kind < 0) return kind;
    if (kind == DAVEOS_RAMFB_HEADLESS) return 0;
    scanout_ = kind == DAVEOS_RAMFB_SCANOUT;
    hdmi::Mode initial{640, 480};
    hdmi::Mode fallback{};
    hdmi_ = kind == DAVEOS_RAMFB_HDMI;
    if (hdmi_) {
      DaveosHdmiPanel panel{};
      const int online = control(ep_.fd(), DAVEOS_SERVICE_IOC_HDMI_PANEL, &panel);
      if (online < 0) return online;
      const hdmi::Monitor monitor(panel);
      initial = monitor.initial();
      fallback = monitor.retry();
      display_ = monitor.preferred();
      if (!display_.width) display_ = {panel.width, panel.height};
      platform_ = DAVEOS_FB_FLAG_BCM2711 | (online ? DAVEOS_FB_FLAG_MAILBOX : 0);
    }
    const int rc = set_mode({initial.width, initial.height, 0, DAVEOS_FB_XRGB8888, 0});
    if (rc < 0) return rc;
    // Firmware can clamp a preferred EDID mode. Retry the original geometry
    // before settling for memory-only, without publishing either attempt.
    if (!scanout_ && fallback.width) {
      const int retry = set_mode({fallback.width, fallback.height, 0, DAVEOS_FB_XRGB8888, 0});
      if (retry < 0 && retry != -ENOMEM) return retry;
    }
    return control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_ANNOUNCE);
  }

  bool handle(const Request& req) {
    if (req.body_case() == Request::kCancelFieldNumber ||
        req.body_case() == Request::kReleaseFieldNumber) {
      return true;  // No per-open state or queued work.
    }
    if (req.body_case() != Request::kDriverIoFieldNumber || !pixels_) {
      return ep_.reply(req, -ENOTSUP);
    }
    const auto& io = req.driver_io();
    const uint32_t n = io.size();
    if (n > ep_.payload_max()) return ep_.reply(req, -EINVAL);
    switch (io.op()) {
      case DAVEOS_FBIOGET_INFO:
        return ep_.reply_data(req, sizeof(info_), [&](uint8_t* out) {
          memcpy(out, &info_, sizeof(info_));
        });
      case DAVEOS_FBIOSET_MODE: {
        DaveosFbMode mode{};
        if (req.payload_size() != sizeof(mode)) return ep_.reply(req, -EINVAL);
        memcpy(&mode, ep_.payload(), sizeof(mode));
        return ep_.reply(req, set_mode(mode));
      }
      case DAVEOS_FBIOFILL: {
        DaveosFbFill rect{};
        if (req.payload_size() != sizeof(rect)) return ep_.reply(req, -EINVAL);
        memcpy(&rect, ep_.payload(), sizeof(rect));
        return ep_.reply(req, fill(rect));
      }
      case DAVEOS_FBIOBLIT:
        return ep_.reply(req, blit(io.arg0(), io.arg1(), io.arg2(), io.arg3(),
                                   req.payload_size()));
      case DAVEOS_FBIOGET_SHM: {
        if (!pixels_.is_shm()) return ep_.reply(req, -ENOTSUP);
        DaveosFbShm shm{};
        memcpy(shm.name, pixels_.shm_name(), sizeof(shm.name));
        shm.size = info_.size;
        return ep_.reply_data(req, sizeof(shm), [&](uint8_t* out) {
          memcpy(out, &shm, sizeof(shm));
        });
      }
      case DAVEOS_FBIOPRESENT:
        return ep_.reply(req, present(io.arg0(), io.arg1(), io.arg2(), io.arg3()));
      case DAVEOS_RAMFB_READ:
      case DAVEOS_RAMFB_WRITE: {
        if (io.offset() > info_.size || n > info_.size - io.offset()) {
          return ep_.reply(req, -EINVAL);
        }
        const uint32_t off = static_cast<uint32_t>(io.offset());
        if (io.op() == DAVEOS_RAMFB_READ) {
          return ep_.reply_data(req, n, [&](uint8_t* out) {
            memcpy(out, pixels_.get() + off, n);
          });
        }
        if (req.payload_size() != n) return ep_.reply(req, -EINVAL);
        memcpy(pixels_.get() + off, ep_.payload(), n);
        return ep_.reply(req, upload(off, n));
      }
      default:
        return ep_.reply(req, -ENOTSUP);
    }
  }

 private:
  int upload(uint32_t off, uint32_t bytes) {
    if (!scanout_ || !bytes) return 0;
    const DaveosRamfbUpload part{
        reinterpret_cast<uintptr_t>(pixels_.get() + off), off, bytes};
    return control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_UPLOAD, &part);
  }

  int upload_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!scanout_ || !w || !h) return 0;
    const DaveosRamfbUploadRect rect{
        reinterpret_cast<uintptr_t>(pixels_.get() + y * info_.stride + x * 4u),
        info_.stride, x, y, w, h};
    return control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_UPLOAD_RECT, &rect);
  }

  int set_mode(const DaveosFbMode& mode) {
    const uint32_t format = mode.format ? mode.format : info_.format;
    if (hdmi_ && (mode.port || format != DAVEOS_FB_XRGB8888)) return -EINVAL;
    if (mode.port > 1 || !mode.width || !mode.height ||
        mode.width > DAVEOS_RAMFB_MAX_WIDTH ||
        mode.height > DAVEOS_RAMFB_MAX_HEIGHT ||
        (format != DAVEOS_FB_XRGB8888 && format != DAVEOS_FB_XBGR8888)) {
      return -EINVAL;
    }
    if (scanout_ && format != DAVEOS_FB_XRGB8888) return -ENOTSUP;
    if (mode.width == info_.width && mode.height == info_.height &&
        (!hdmi_ || scanout_)) {
      info_.port = mode.port;
      info_.format = format;
      return 0;
    }

    const uint32_t stride = (mode.width * 4u + 63u) & ~63u;
    const uint32_t bytes = stride * mode.height;
    Surface fresh;
    if (!fresh.allocate(bytes, ++surface_gen_)) return -ENOMEM;
    if (!scanout_ && pixels_) {
      memcpy(fresh.get(), pixels_.get(), std::min(info_.size, bytes));
    } else if ((scanout_ || hdmi_) && !pixels_) {
      // Keep the original startup bars until the compositor paints.
      constexpr uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
                                   0xff00ff, 0xff0000, 0x0000ff, 0};
      auto* row = reinterpret_cast<uint32_t*>(fresh.get());
      for (uint32_t x = 0; x < mode.width; ++x) row[x] = bars[x * 8 / mode.width];
      for (uint32_t y = 1; y < mode.height; ++y) {
        memcpy(fresh.get() + y * stride, fresh.get(), stride);
      }
    }
    const DaveosRamfbConfig cfg{mode.width, mode.height, stride};
    const int rc = control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_CONFIGURE, &cfg);
    if (hdmi_ && rc == -ENOTSUP && scanout_) {
      // Firmware restored our old geometry, possibly at a fresh address.
      if (int repaint = upload(0, info_.size); repaint < 0) return repaint;
    }
    if (rc < 0) return rc;
    if (hdmi_) scanout_ = rc == DAVEOS_RAMFB_SCANOUT;
    pixels_ = std::move(fresh);
    uint32_t flags = platform_;
    if (scanout_) flags |= DAVEOS_FB_FLAG_SCANOUT | (hdmi_ ? 0 : DAVEOS_FB_FLAG_RAMFB);
    info_ = {mode.width, mode.height, stride, 32, format, bytes, mode.port,
             flags, display_.width, display_.height};
    return upload(0, bytes);
  }

  int fill(const DaveosFbFill& rect) {
    const int64_t left = std::max<int64_t>(0, rect.x);
    const int64_t top = std::max<int64_t>(0, rect.y);
    const int64_t right =
        std::min<int64_t>(info_.width, int64_t{rect.x} + rect.width);
    const int64_t bottom =
        std::min<int64_t>(info_.height, int64_t{rect.y} + rect.height);
    if (left >= right || top >= bottom) return 0;
    for (int64_t y = top; y < bottom; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(pixels_.get() + y * info_.stride);
      std::fill(row + left, row + right, rect.color);
    }
    return upload_rect(static_cast<uint32_t>(left), static_cast<uint32_t>(top),
                       static_cast<uint32_t>(right - left),
                       static_cast<uint32_t>(bottom - top));
  }

  int blit(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bytes) {
    if (!w || !h || x >= info_.width || y >= info_.height ||
        w > info_.width - x || h > info_.height - y || bytes != w * h * 4u) {
      return -EINVAL;
    }
    const uint32_t off = y * info_.stride + x * 4u;
    const uint32_t row = w * 4u;
    uint8_t* dst = pixels_.get() + off;
    if (row == info_.stride) {
      memcpy(dst, ep_.payload(), bytes);
    } else {
      for (uint32_t i = 0; i < h; ++i) {
        memcpy(dst + i * info_.stride, ep_.payload() + i * row, row);
      }
    }
    return upload_rect(x, y, w, h);
  }

  int present(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!w || !h || x >= info_.width || y >= info_.height ||
        w > info_.width - x || h > info_.height - y) {
      return -EINVAL;
    }
    return upload_rect(x, y, w, h);
  }

  Endpoint& ep_;
  bool hdmi_ = false;
  hdmi::Mode display_{};
  uint32_t platform_ = 0;
  bool scanout_ = false;
  uint32_t surface_gen_ = 0;
  DaveosFbInfo info_{};
  Surface pixels_;
};

}  // namespace

int main() {
  static Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) return 1;
  Framebuffer fb(ep);
  if (const int rc = fb.start(); rc < 0) {
    fprintf(stderr, "ramfbd: startup: %s\n", strerror(-rc));
    return 1;
  }
  // Also ready on a serial-only boot: no /dev/fb0 and no respawn loop.
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    if (!fb.handle(*req)) return 1;
  }
  return 0;
}
