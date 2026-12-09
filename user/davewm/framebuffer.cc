// SPDX-License-Identifier: Apache-2.0

#include "framebuffer.h"

#include "draw.h"
#include "protocol.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace davewm {

Result<Framebuffer> Framebuffer::open() {
  Framebuffer fb;
  fb.fd_ = UniqueFd(::open("/dev/fb0", O_RDWR | O_CLOEXEC));
  if (!fb.fd_) {
    return fail_errno("open /dev/fb0");
  }
  if (ioctl(fb.fd_.get(), DAVEOS_FBIOGET_INFO, &fb.info_) != 0) {
    return fail_errno("FBIOGET_INFO");
  }
  if (fb.info_.width < 2560 || fb.info_.height < 1920) {
    DaveosFbMode want{};
    want.width = 2560;
    want.height = 1920;
    want.format = DAVEOS_FB_XRGB8888;
    want.port = fb.info_.port;
    if (ioctl(fb.fd_.get(), DAVEOS_FBIOSET_MODE, &want) == 0) {
      (void)ioctl(fb.fd_.get(), DAVEOS_FBIOGET_INFO, &fb.info_);
    }
  }
  fb.scene_.assign(static_cast<size_t>(fb.info_.stride) * fb.info_.height, 0);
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
  if (w <= 0 || h <= 0) {
    return;
  }
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  for (int row = 0; row < h; row++) {
    const uint64_t off = static_cast<uint64_t>(y + row) * stride +
                         static_cast<uint64_t>(x) * 4;
    (void)write_at(off, scene_.data() + off, row_bytes);
  }
}

bool Framebuffer::write_full() {
  return write_at(0, scene_.data(), scene_.size());
}

}  // namespace davewm
