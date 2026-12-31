#pragma once

#include "service_ramfb_abi.h"

namespace hdmi {

struct Mode {
  uint32_t width, height;
};

class Monitor {
 public:
  explicit Monitor(const DaveosHdmiPanel& panel);
  Mode preferred() const;  // First native EDID timing, or {0, 0}.
  Mode initial() const;    // Boot mode within the framebuffer limits.
  Mode retry() const;      // Usable prior geometry if the first choice fails.

 private:
  Mode preferred_{};
  Mode initial_;
  Mode retry_{};
};

}  // namespace hdmi
