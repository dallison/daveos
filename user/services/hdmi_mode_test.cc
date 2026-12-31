#include "hdmi_mode.h"

#include <stdio.h>
#include <stdlib.h>

namespace {

using hdmi::Mode;
constexpr Mode kFallback{1920, 1080};
constexpr Mode kNative{2560, 1440};
constexpr Mode kFirmware{1280, 720};

void check(const char* name, const DaveosHdmiPanel& panel, Mode preferred,
           Mode initial, Mode retry = {}) {
  const hdmi::Monitor monitor(panel);
  const Mode p = monitor.preferred();
  const Mode i = monitor.initial();
  const Mode r = monitor.retry();
  if (p.width != preferred.width || p.height != preferred.height ||
      i.width != initial.width || i.height != initial.height ||
      r.width != retry.width || r.height != retry.height) {
    fprintf(stderr, "hdmi_mode_test: %s: preferred %ux%u, initial %ux%u, retry %ux%u\n",
            name, p.width, p.height, i.width, i.height, r.width, r.height);
    exit(1);
  }
}

void checksum(uint8_t* block) {
  unsigned sum = 0;
  for (unsigned i = 0; i < 127; ++i) sum += block[i];
  block[127] = static_cast<uint8_t>(0u - sum);
}

void timing(uint8_t* dtd, Mode mode) {
  dtd[1] = 1;  // Nonzero pixel clock.
  dtd[2] = static_cast<uint8_t>(mode.width);
  dtd[4] = static_cast<uint8_t>((mode.width >> 8) << 4);
  dtd[5] = static_cast<uint8_t>(mode.height);
  dtd[7] = static_cast<uint8_t>((mode.height >> 8) << 4);
}

void check_base() {
  DaveosHdmiPanel panel{};
  check("missing", panel, {}, kFallback);
  panel.width = 4097;
  panel.height = 2160;
  check("too wide", panel, {}, kFallback);
  panel.width = 1280;
  panel.height = 479;
  check("too short", panel, {}, kFallback);
  panel.height = 720;
  check("firmware only", panel, {}, kFirmware);

  auto& base = panel.edid[0];
  for (unsigned i = 1; i <= 6; ++i) base[i] = 0xff;
  timing(base + 54, kFirmware);
  base[55] = 0;  // Monitor descriptor, not a timing.
  timing(base + 72, {639, 480});
  checksum(base);
  check("no usable timing", panel, {}, kFirmware);
  timing(base + 90, kNative);
  checksum(base);
  check("unlisted firmware", panel, kNative, kNative, kFirmware);
  panel.width = 0;
  check("missing firmware", panel, kNative, kNative);
  panel.width = 1280;
  timing(base + 108, kFirmware);
  checksum(base);
  check("last base timing", panel, kNative, kFirmware);

  ++base[127];
  check("bad checksum", panel, {}, kFirmware);
  base[1] = 0;
  checksum(base);
  check("bad header", panel, {}, kFirmware);
  base[1] = 0xff;
  timing(base + 90, {3840, 2400});
  checksum(base);
  check("oversize native", panel, {3840, 2400}, kFirmware);
  panel.height = 2161;
  check("both oversize", panel, {3840, 2400}, kFallback);
}

void check_cta() {
  DaveosHdmiPanel panel{};
  auto& base = panel.edid[0];
  for (unsigned i = 1; i <= 6; ++i) base[i] = 0xff;
  timing(base + 54, kNative);
  base[126] = 1;
  checksum(base);
  auto& cta = panel.edid[1];
  cta[0] = 2;
  cta[2] = 9;
  cta[4] = 0x21;  // Audio block, not a video mode.
  cta[5] = 4;
  cta[6] = 0x42;  // Two VICs, the first unknown.
  cta[7] = 0x7f;
  constexpr struct {
    uint8_t vic;
    Mode mode;
  } cases[] = {
      {1, {640, 480}},    {3, {720, 480}},    {18, {720, 576}},
      {34, {1920, 1080}}, {97, {3840, 2160}}, {102, {4096, 2160}},
  };
  for (const auto& test : cases) {
    panel.width = test.mode.width;
    panel.height = test.mode.height;
    cta[8] = test.vic;
    checksum(cta);
    check("CTA video mode", panel, kNative, test.mode);
  }
  panel.width = kFirmware.width;
  panel.height = kFirmware.height;
  cta[8] = 0x80 | 4;
  checksum(cta);
  check("native VIC flag", panel, kNative, kFirmware);
  ++cta[127];
  check("bad CTA checksum", panel, kNative, kNative, kFirmware);
  cta[6] = 0x43;
  checksum(cta);
  check("truncated video block", panel, kNative, kNative, kFirmware);
  cta[2] = 255;
  checksum(cta);
  check("invalid CTA offset", panel, kNative, kNative, kFirmware);
  cta[2] = 9;
  cta[6] = 0x42;
  cta[8] = 16;
  checksum(cta);
  check("unrelated VIC", panel, kNative, kNative, kFirmware);
  timing(cta + 9, kFirmware);
  checksum(cta);
  check("CTA detailed timing", panel, kNative, kFirmware);
  base[126] = 0;
  checksum(base);
  check("unadvertised extension", panel, kNative, kNative, kFirmware);
}

}  // namespace

int main() {
  check_base();
  check_cta();
  puts("HDMI-MODE-PASS");
  return 0;
}
