#include "loaded_device.h"

#include "poll.h"
#include "vfs.h"

#include <new>

LoadedDevice::LoadedDevice(uint32_t rdev, const char* name, int flags)
    : rdev_(rdev), name_(name != nullptr ? name : ""), flags_(flags) {}

uint32_t LoadedDevice::mode() const { return VFS_S_IFCHR | 0666; }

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
