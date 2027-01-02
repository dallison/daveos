#pragma once

#include <cstdint>
#include <span>

// BCM2711 property channel. Each client keeps one instance in the kernel
// image, so a late reply can never overwrite a stack or a recycled page.
class VideoCoreMailbox {
 public:
  [[nodiscard]] bool call(std::span<uint32_t> message);

 private:
  alignas(64) uint32_t dma_[64]{};
  bool stalled_ = false;
};
