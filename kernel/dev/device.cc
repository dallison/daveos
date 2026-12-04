#include "device.h"

#include "vfs.h"

#include <string.h>

KResult<int64_t> Device::read(uintptr_t, size_t) {
  return kerr_t<int64_t>(KError::Inval);
}

KResult<int64_t> Device::write(uintptr_t, size_t) {
  return kerr_t<int64_t>(KError::Inval);
}

KResult<int64_t> Device::ioctl(unsigned long, uintptr_t) {
  return kerr_t<int64_t>(KError::Inval);
}

KResult<int64_t> Device::seek(int64_t, int) {
  return kerr_t<int64_t>(KError::Inval);
}

uint16_t Device::poll(uint16_t) const { return 0; }

void Device::poll_subscribe(PollWaiter*) {}

void Device::poll_unsubscribe(PollWaiter*) {}

KStatus Device::fill_status(DaveWireStatus* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  memset(out, 0, sizeof(*out));
  out->device = 1;
  out->inode = reinterpret_cast<uintptr_t>(this);
  out->hard_link_count = 1;
  out->mode = mode();
  return kok();
}
