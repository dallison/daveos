/* QEMU virt framebuffer driver. The surface lives here, even without a
 * window. With -device ramfb, upload changed bytes to the host scanout. */
#include "fb_abi.h"
#include "service.h"
#include "service_ramfb_abi.h"

#include <algorithm>
#include <errno.h>
#include <memory>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Request;

int control(int fd, unsigned long op, const void* arg = nullptr) {
  return static_cast<int>(syscall(SYS_ioctl, fd, op, arg));  // raw -errno
}

class Framebuffer {
 public:
  explicit Framebuffer(Endpoint& ep) : ep_(ep) {}

  int start() {
    const int kind = control(ep_.fd(), DAVEOS_SERVICE_IOC_RAMFB_PROBE);
    if (kind < 0) return kind;
    if (kind == DAVEOS_RAMFB_HEADLESS) return 0;
    scanout_ = kind == DAVEOS_RAMFB_SCANOUT;
    const int rc = set_mode({640, 480, 0, DAVEOS_FB_XRGB8888, 0});
    if (rc < 0) return rc;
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

  int set_mode(const DaveosFbMode& mode) {
    const uint32_t format = mode.format ? mode.format : info_.format;
    if (mode.port > 1 || !mode.width || !mode.height ||
        mode.width > DAVEOS_RAMFB_MAX_WIDTH ||
        mode.height > DAVEOS_RAMFB_MAX_HEIGHT ||
        (format != DAVEOS_FB_XRGB8888 && format != DAVEOS_FB_XBGR8888)) {
      return -EINVAL;
    }
    if (scanout_ && format != DAVEOS_FB_XRGB8888) return -ENOTSUP;
    if (mode.width == info_.width && mode.height == info_.height) {
      info_.port = mode.port;
      info_.format = format;
      return 0;
    }

    const uint32_t stride = (mode.width * 4u + 63u) & ~63u;
    const uint32_t bytes = stride * mode.height;
    std::unique_ptr<uint8_t[]> fresh(new (std::nothrow) uint8_t[bytes]());
    if (!fresh) return -ENOMEM;
    if (!scanout_ && pixels_) {
      memcpy(fresh.get(), pixels_.get(), std::min(info_.size, bytes));
    } else if (scanout_ && !pixels_) {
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
    if (rc < 0) return rc;
    pixels_ = std::move(fresh);
    const uint32_t flags =
        scanout_ ? DAVEOS_FB_FLAG_SCANOUT | DAVEOS_FB_FLAG_RAMFB : 0;
    info_ = {mode.width, mode.height, stride, 32, format, bytes, mode.port,
             flags, 0, 0};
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
    const uint32_t off = top * info_.stride + left * 4;
    for (int64_t y = top; y < bottom; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(pixels_.get() + y * info_.stride);
      std::fill(row + left, row + right, rect.color);
    }
    return upload(off, (bottom - top - 1) * info_.stride + (right - left) * 4);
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
    return upload(off, (h - 1) * info_.stride + row);
  }

  Endpoint& ep_;
  bool scanout_ = false;
  DaveosFbInfo info_{};
  std::unique_ptr<uint8_t[]> pixels_;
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
