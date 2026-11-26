#include "loaded_device.h"

#include "vfs.h"

LoadedDevice::LoadedDevice(uint32_t rdev, const char* name, int flags)
    : rdev_(rdev), name_(name != nullptr ? name : ""), flags_(flags) {}

uint32_t LoadedDevice::mode() const { return VFS_S_IFCHR | 0666; }
