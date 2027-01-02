// SPDX-License-Identifier: Apache-2.0

#include "framebuffer.h"

#include "draw.h"
#include "log.h"
#include "protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace davewm {

Framebuffer::~Framebuffer() { unmap_shm(); }

Framebuffer::Framebuffer(Framebuffer&& other) noexcept
    : fd_(std::move(other.fd_)),
      info_(other.info_),
      blit_ok_(other.blit_ok_),
      shm_ptr_(other.shm_ptr_),
      shm_size_(other.shm_size_),
      scene_(std::move(other.scene_)),
      cursor_patch_(std::move(other.cursor_patch_)) {
  other.shm_ptr_ = nullptr;
  other.shm_size_ = 0;
}

Framebuffer& Framebuffer::operator=(Framebuffer&& other) noexcept {
  if (this != &other) {
    unmap_shm();
    fd_ = std::move(other.fd_);
    info_ = other.info_;
    blit_ok_ = other.blit_ok_;
    shm_ptr_ = other.shm_ptr_;
    shm_size_ = other.shm_size_;
    scene_ = std::move(other.scene_);
    cursor_patch_ = std::move(other.cursor_patch_);
    other.shm_ptr_ = nullptr;
    other.shm_size_ = 0;
  }
  return *this;
}

void Framebuffer::unmap_shm() {
  if (shm_ptr_ != nullptr) {
    ::munmap(shm_ptr_, shm_size_);
    shm_ptr_ = nullptr;
    shm_size_ = 0;
  }
}

Result<Framebuffer> Framebuffer::open() {
  Framebuffer fb;
  fb.fd_ = UniqueFd(::open("/dev/fb0", O_RDWR | O_CLOEXEC));
  if (!fb.fd_) {
    return fail_errno("open /dev/fb0");
  }
  if (ioctl(fb.fd_.get(), DAVEOS_FBIOGET_INFO, &fb.info_) != 0) {
    return fail_errno("FBIOGET_INFO");
  }
  // On hardware HDMI scanouts (Pi 4/5 mailbox), keep the monitor's native
  // EDID resolution so pixels map 1:1 with zero HVS scaling blur. Only
  // modeset up on virtual/ramfb scanouts (QEMU starts at 640x480).
  const bool hw_hdmi = (fb.info_.flags & DAVEOS_FB_FLAG_MAILBOX) != 0 &&
                       (fb.info_.flags & DAVEOS_FB_FLAG_SCANOUT) != 0 &&
                       fb.info_.width >= 640 && fb.info_.height >= 480;
  if (!hw_hdmi && (fb.info_.width < 2560 || fb.info_.height < 1920)) {
    DaveosFbMode want{};
    want.width = 2560;
    want.height = 1920;
    want.format = DAVEOS_FB_XRGB8888;
    want.port = fb.info_.port;
    if (ioctl(fb.fd_.get(), DAVEOS_FBIOSET_MODE, &want) == 0) {
      (void)ioctl(fb.fd_.get(), DAVEOS_FBIOGET_INFO, &fb.info_);
    }
  }
  log_fmt("davewm: fb {}x{} stride={} flags=0x{:x} display={}x{}",
          fb.info_.width, fb.info_.height, fb.info_.stride, fb.info_.flags,
          fb.info_.display_width, fb.info_.display_height);
  const size_t bytes = static_cast<size_t>(fb.info_.stride) * fb.info_.height;
  DaveosFbShm shm{};
  if (ioctl(fb.fd_.get(), DAVEOS_FBIOGET_SHM, &shm) == 0 &&
      shm.size >= bytes && shm.name[0] == '/') {
    shm.name[sizeof(shm.name) - 1] = '\0';
    int shm_fd = ::shm_open(shm.name, O_RDWR, 0);
    if (shm_fd >= 0) {
      void* mapped =
          ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
      ::close(shm_fd);
      if (mapped != MAP_FAILED) {
        fb.shm_ptr_ = static_cast<uint8_t*>(mapped);
        fb.shm_size_ = bytes;
        log_fmt("davewm: shared fb surface {} ({} bytes)", shm.name, bytes);
      }
    }
  }
  if (fb.shm_ptr_ == nullptr) {
    fb.scene_.assign(bytes, 0);
  }
  fb.cursor_patch_.assign(static_cast<size_t>(fb.info_.stride) * kCursorPatchH,
                          0);
  return fb;
}

bool Framebuffer::write_at(uint64_t off, const uint8_t* buf, size_t n) {
  if (lseek(fd_.get(), static_cast<off_t>(off), SEEK_SET) < 0) {
    return false;
  }
  return write_all(fd_.get(), reinterpret_cast<const char*>(buf), n);
}

bool Framebuffer::blit_buffer(int x, int y, int w, int h, const uint8_t* src,
                              uint32_t src_stride) {
  if (w <= 0 || h <= 0 || src == nullptr || src_stride == 0) {
    return true;
  }
  if (blit_ok_) {
    DaveosFbBlit req{};
    req.src = reinterpret_cast<uint64_t>(src);
    req.src_stride = src_stride;
    req.x = x;
    req.y = y;
    req.width = w;
    req.height = h;
    if (ioctl(fd_.get(), DAVEOS_FBIOBLIT, &req) == 0) {
      return true;
    }
    if (errno == ENOTSUP || errno == EINVAL) {
      blit_ok_ = false;
    } else {
      return false;
    }
  }
  const uint32_t stride = info_.stride;
  const size_t row_bytes = static_cast<size_t>(w) * 4u;
  for (int row = 0; row < h; row++) {
    const uint64_t off =
        static_cast<uint64_t>(y + row) * stride + static_cast<uint64_t>(x) * 4u;
    if (!write_at(off, src + static_cast<size_t>(row) * src_stride, row_bytes)) {
      return false;
    }
  }
  return true;
}

bool Framebuffer::present_rect(int x, int y, int w, int h) {
  DaveosFbPresent req{x, y, w, h};
  return ioctl(fd_.get(), DAVEOS_FBIOPRESENT, &req) == 0;
}

void Framebuffer::blit_rect(int x, int y, int w, int h) {
  const int sw = width();
  const int sh = height();
  const uint32_t stride = info_.stride;
  if (w <= 0 || h <= 0) {
    return;
  }
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > sw) {
    w = sw - x;
  }
  if (y + h > sh) {
    h = sh - y;
  }
  if (w <= 0 || h <= 0 || stride == 0) {
    return;
  }
  if (shm_ptr_ != nullptr) {
    (void)present_rect(x, y, w, h);
    return;
  }
  const uint64_t off =
      static_cast<uint64_t>(y) * stride + static_cast<uint64_t>(x) * 4u;
  if (off >= scene_.size()) {
    return;
  }
  (void)blit_buffer(x, y, w, h, scene_.data() + off, stride);
}

bool Framebuffer::write_full() {
  if (shm_ptr_ != nullptr) {
    return present_rect(0, 0, width(), height());
  }
  return blit_buffer(0, 0, width(), height(), scene_.data(), stride());
}

}  // namespace davewm
