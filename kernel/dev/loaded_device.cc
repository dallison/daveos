#include "loaded_device.h"

#include "poll.h"
#include "random.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>

LoadedDevice::LoadedDevice(uint32_t rdev, const char* name, int flags)
    : rdev_(rdev), name_(name != nullptr ? name : ""), flags_(flags) {}

uint32_t LoadedDevice::mode() const { return VFS_S_IFCHR | 0666; }

KStatus LoadedDevice::fill_status(DaveWireStatus* out) const {
  if (auto st = Device::fill_status(out); !st) {
    return st;
  }
  out->rdev = rdev_;
  return kok();
}

NullDevice::NullDevice(int flags)
    : LoadedDevice(VFS_RDEV_NULL, "null", flags) {}

KResult<std::unique_ptr<LoadedDevice>> NullDevice::open(int flags) const {
  auto* inst = new (std::nothrow) NullDevice(flags);
  if (inst == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  return std::unique_ptr<LoadedDevice>(inst);
}

KResult<int64_t> NullDevice::read(uintptr_t, size_t) { return int64_t{0}; }

KResult<int64_t> NullDevice::write(uintptr_t, size_t len) {
  return static_cast<int64_t>(len);
}

uint16_t NullDevice::poll(uint16_t events) const {
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}

RandomDevice::RandomDevice(uint32_t rdev, const char* name, int flags)
    : LoadedDevice(rdev, name, flags) {}

KResult<std::unique_ptr<LoadedDevice>> RandomDevice::open(int flags) const {
  auto* inst = new (std::nothrow) RandomDevice(rdev_, name_, flags);
  if (inst == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  return std::unique_ptr<LoadedDevice>(inst);
}

KResult<int64_t> RandomDevice::read(uintptr_t user_buf, size_t len) {
  uint8_t chunk[256];
  size_t done = 0;
  while (done < len) {
    size_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
    Random::fill(chunk, n);
    if (!UAccess::copyout(user_buf + done, chunk, n)) {
      if (done == 0) {
        return kerr_t<int64_t>(KError::Fault);
      }
      break;
    }
    done += n;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> RandomDevice::write(uintptr_t, size_t len) {
  /* Linux accepts and ignores entropy writes; match that. */
  return static_cast<int64_t>(len);
}

uint16_t RandomDevice::poll(uint16_t events) const {
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}
