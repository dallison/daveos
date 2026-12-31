#include "hdmi_mode.h"

namespace hdmi {
namespace {

using Block = uint8_t[128];

bool fits(Mode mode) {
  return mode.width >= 640 && mode.width <= DAVEOS_RAMFB_MAX_WIDTH &&
         mode.height >= 480 && mode.height <= DAVEOS_RAMFB_MAX_HEIGHT;
}

bool same(Mode a, Mode b) {
  return a.width == b.width && a.height == b.height;
}

bool checksum_ok(const Block& block) {
  unsigned sum = 0;
  for (uint8_t byte : block) sum += byte;
  return (sum & 0xff) == 0;
}

bool valid_base(const Block& base) {
  constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
  for (unsigned i = 0; i < sizeof(header); ++i) {
    if (base[i] != header[i]) return false;
  }
  return checksum_ok(base);
}

Mode timing(const uint8_t* dtd) {
  if (!dtd[0] && !dtd[1]) return {};  // Zero pixel clock: not a timing.
  const uint32_t width = dtd[2] | ((dtd[4] & 0xf0u) << 4);
  const uint32_t height = dtd[5] | ((dtd[7] & 0xf0u) << 4);
  if (width < 640 || height < 480) return {};
  return {width, height};
}

Mode vic_mode(unsigned vic) {
  if (vic == 1) return {640, 480};
  if (vic == 2 || vic == 3) return {720, 480};
  if (vic == 4 || vic == 19) return {1280, 720};
  if (vic == 5 || vic == 16 || vic == 20 || (vic >= 31 && vic <= 34))
    return {1920, 1080};
  if (vic == 17 || vic == 18) return {720, 576};
  if (vic >= 93 && vic <= 97) return {3840, 2160};
  if (vic >= 98 && vic <= 102) return {4096, 2160};
  return {};
}

bool cta_lists(const Block& cta, Mode mode) {
  const unsigned end = cta[2];  // Start of detailed timings.
  if (cta[0] != 0x02 || end < 4 || end > 127 || !checksum_ok(cta))
    return false;

  for (unsigned off = 4; off < end;) {
    const unsigned tag = cta[off++];
    const unsigned next = off + (tag & 0x1f);
    if (next > end) break;
    if ((tag >> 5) == 2) {  // Video data block.
      for (unsigned i = off; i < next; ++i) {
        if (same(vic_mode(cta[i] & 0x7f), mode)) return true;
      }
    }
    off = next;
  }
  for (unsigned off = end; off + 18 <= 127; off += 18) {
    if (same(timing(cta + off), mode)) return true;
  }
  return false;
}

}  // namespace

Monitor::Monitor(const DaveosHdmiPanel& panel) {
  const Mode firmware{panel.width, panel.height};
  initial_ = fits(firmware) ? firmware : Mode{1920, 1080};
  const auto& base = panel.edid[0];
  if (!valid_base(base)) return;

  bool listed = false;
  for (unsigned off = 54; off + 18 <= 126; off += 18) {
    const Mode mode = timing(base + off);
    if (!mode.width) continue;
    if (!preferred_.width) preferred_ = mode;
    if (same(mode, firmware)) listed = true;
  }

  // Resizing the framebuffer without changing the HDMI timing can blur
  // the image. Keep a listed firmware mode even when it isn't native.
  if (!fits(preferred_)) return;
  if (fits(firmware) &&
      (listed || (base[126] && cta_lists(panel.edid[1], firmware))))
    return;
  if (fits(firmware)) retry_ = firmware;
  initial_ = preferred_;
}

Mode Monitor::preferred() const { return preferred_; }

Mode Monitor::initial() const { return initial_; }

Mode Monitor::retry() const { return retry_; }

}  // namespace hdmi
