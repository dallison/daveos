// One private backing descriptor per attachment. No path lookup in the
// driver's namespace, and no reuse of a previous generation's object ID.
#include "service.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

namespace {
using daveos::service::Endpoint;
using daveos::service::Request;

constexpr uint32_t kSector = 512;
uint8_t buffer[DAVEOS_BLK_MAX_IO];

struct Image {
  uint64_t id = 0;
  uint64_t bytes = 0;
  int fd = -1;

  int attach(Endpoint& ep, const Request& req) {
    uint64_t request = req.request_id();
    int grant = daveos::service::fd_result(syscall(
        SYS_ioctl, ep.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_MOUNT_FD), &request));
    if (grant < 0) return -errno;
    const off_t size = lseek(grant, 0, SEEK_END);
    if (size <= 0 || uint64_t(size) > uint64_t(UINT32_MAX) * kSector) {
      close(grant);
      return -EINVAL;
    }
    id = req.object_id();
    bytes = size;
    fd = grant;
    return 0;
  }

  void release() {
    if (fd >= 0) close(fd);
    fd = -1;
    id = 0;
  }

  bool serve(Endpoint& ep, const Request& req) {
    const auto& io = req.driver_io();
    const uint64_t offset = io.offset();
    const uint32_t size = io.size();
    if (io.op() == DAVEOS_BLK_FLUSH || io.op() == DAVEOS_LOOP_DETACH) {
      if (offset || size || req.payload_size()) return ep.reply(req, -EINVAL);
      const int rc = fsync(fd) < 0 ? -errno : 0;
      if (io.op() == DAVEOS_LOOP_DETACH) release();
      return ep.reply(req, rc);
    }
    const bool read = io.op() == DAVEOS_BLK_READ;
    if ((!read && io.op() != DAVEOS_BLK_WRITE) || !size || size > sizeof(buffer) ||
        size % kSector || offset % kSector || offset >= bytes ||
        size > ((bytes - offset + kSector - 1) / kSector) * kSector ||
        req.payload_size() != (read ? 0 : size)) return ep.reply(req, -EINVAL);
    // The block interface rounds up. Never extend a short final sector.
    const size_t n = bytes - offset < size ? bytes - offset : size;
    if (!read) {
      return ep.reply(req, pwrite(fd, ep.payload(), n, offset) ==
                               static_cast<ssize_t>(n) ? 0 : -EIO);
    }
    if (pread(fd, buffer, n, offset) != static_cast<ssize_t>(n))
      return ep.reply(req, -EIO);
    return ep.reply_data(req, size, [&](uint8_t* dst) {
      memcpy(dst, buffer, n);
      memset(dst + n, 0, size - n);
    });
  }
};

bool dispatch(Endpoint& ep, const Request& req) {
  static Image images[4];
  if (req.body_case() == Request::kCancelFieldNumber) return true;
  Image* found = nullptr;
  Image* available = nullptr;
  for (auto& image : images) {
    if (image.fd < 0) available = &image;
    else if (image.id == req.object_id()) found = &image;
  }
  if (req.body_case() == Request::kReleaseFieldNumber) {
    if (found) found->release();
    return true;
  }
  if (req.body_case() != Request::kDriverIoFieldNumber || !req.object_id())
    return ep.reply(req, -EINVAL);
  if (req.driver_io().op() == DAVEOS_LOOP_ATTACH) {
    if (found || !available) return ep.reply(req, -EBUSY);
    return ep.reply(req, available->attach(ep, req));
  }
  return found ? found->serve(ep, req) : ep.reply(req, -EIO);
}
}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) return 1;
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    if (!dispatch(ep, *req)) break;
  }
  return 0;
}
