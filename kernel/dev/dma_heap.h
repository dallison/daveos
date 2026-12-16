#pragma once

#include "loaded_device.h"

/*
 * /dev/dma_heap/system. DMA_HEAP_IOCTL_ALLOC installs a dma-buf fd backed
 * by a contiguous pinned buffer.
 */
class DmaHeapDevice final : public LoadedDevice {
 public:
  explicit DmaHeapDevice(int flags = 0);

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override;
};
