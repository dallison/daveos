#pragma once

#include "board.h"
#include "kresult.h"
#include "service_ramfb_abi.h"
#include "videocore.h"

#if defined(DAVEOS_BOARD_RPI4) && DAVEOS_CONFIG_SERVICES && !DAVEOS_CONFIG_SAFETY
// One firmware-owned HDMI0 buffer, serialized by the display endpoint lock.
// No process maps the buffer. Its lifetime is independent of the endpoint.
class HdmiScanout {
 public:
  [[nodiscard]] bool panel(DaveosHdmiPanel& out);
  [[nodiscard]] KResult<int64_t> configure(const DaveosRamfbConfig& mode,
                                            bool announced);
  [[nodiscard]] KResult<int64_t> upload(const DaveosRamfbConfig& mode,
                                        const DaveosRamfbUpload& part) const;
  [[nodiscard]] KResult<int64_t> upload_rect(
      const DaveosRamfbConfig& mode, const DaveosRamfbUploadRect& rect) const;

 private:
  [[nodiscard]] bool select_hdmi0();
  [[nodiscard]] bool acquire(const DaveosRamfbConfig& mode, bool adopt);
  [[nodiscard]] bool release();
  void start_audio();

  VideoCoreMailbox mailbox_;
  uintptr_t vc_start_ = 0, vc_end_ = 0;
  bool audio_started_ = false;
  bool available_ = false;
  bool allocated_ = false;
  uint8_t* pixels_ = nullptr;
  uint32_t width_ = 0, height_ = 0, pitch_ = 0;
};
#endif
