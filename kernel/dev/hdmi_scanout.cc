#include "hdmi_scanout.h"

#if defined(DAVEOS_BOARD_RPI4) && DAVEOS_CONFIG_SERVICES && !DAVEOS_CONFIG_SAFETY
#include "cpu.h"
#include "hdmi_pcm.h"
#include "physmem.h"
#include "uaccess.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint32_t kGetVcMemory = 0x10006, kGetEdid = 0x30020;
constexpr uint32_t kGetCount = 0x40013, kGetId = 0x40016, kGetTiming = 0x40017;
constexpr uint32_t kSelect = 0x48013, kHdmi0 = 2;
constexpr uint32_t kAllocate = 0x40001, kRelease = 0x48001;
constexpr uint32_t kSize = 0x40003, kDepth = 0x40005, kOrder = 0x40006;
constexpr uint32_t kPitch = 0x40008, kSetSize = 0x48003, kSetVirtual = 0x48004;
constexpr uint32_t kSetDepth = 0x48005, kSetOrder = 0x48006, kSetOffset = 0x48009;

// Firmware responses must identify the requested tag and return every byte
// the caller will read. The overall success word alone is insufficient.
constexpr bool answered(const uint32_t* tag, uint32_t id, uint32_t bytes) {
  return tag[0] == id && tag[1] == bytes && tag[2] == (0x80000000u | bytes);
}

constexpr uintptr_t physical(uint32_t bus) {
  return (bus & 0xc0000000u) == 0xc0000000u ? bus & 0x3fffffffu : bus;
}

constexpr bool fits(uintptr_t start, uintptr_t end, uintptr_t base, uint32_t bytes,
                    uint32_t pitch, const DaveosRamfbConfig& mode) {
  return base >= start && base < end && bytes <= end - base && !(base & 63u) &&
         !(pitch & 3u) && pitch >= mode.width * 4u && uint64_t{pitch} * mode.height <= bytes;
}

// A physical row may be shorter than the daemon's padded row, but never
// shorter than the visible pixels. Check both the allocation and its extent.
constexpr DaveosRamfbConfig kOddMode{321, 2, 1344};
static_assert(fits(0x38000000, 0x40000000, physical(0xf8000000), 2568, 1284, kOddMode));
static_assert(!fits(0x38000000, 0x40000000, 0x38000000, 2568, 1280, kOddMode));
static_assert(!fits(0x38000000, 0x40000000, 0x38000000, 2567, 1284, kOddMode));
static_assert(!fits(0x38000000, 0x40000000, 0x3ffff800, 2568, 1284, kOddMode));
static_assert(!fits(0x38000000, 0x40000000, 0x38000000, 2568, 0x80000004, kOddMode));

bool reserved(uintptr_t base, uintptr_t end) {
  if (!base || end <= base || end > 0x40000000u) return false;
  const auto dtb = PhysMem::dtb_phys_range();
  if (base < dtb.end && end > dtb.base) return false;
  for (size_t i = 0; i < PhysMem::region_count(); ++i) {
    const auto bank = PhysMem::region(i);
    if (base < bank.end && end > bank.base) return false;
  }
  return true;
}

}  // namespace

bool HdmiScanout::select_hdmi0() {
  uint32_t count[] = {28, 0, kGetCount, 4, 0, 0, 0};
  uint32_t display = 0;
  bool multiple = false;
  if (mailbox_.call(count) && answered(count + 2, kGetCount, 4)) {
    if (count[5] == 0 || count[5] > 8) return false;
    multiple = count[5] > 1;
    bool identified = false;
    for (uint32_t i = 0; i < count[5]; ++i) {
      uint32_t id[] = {28, 0, kGetId, 4, 0, i, 0};
      if (!mailbox_.call(id) || !answered(id + 2, kGetId, 4)) continue;
      if (id[5] == kHdmi0) {
        display = i;
        identified = true;
        break;
      }
      if (count[5] == 1) return false;
    }
    if (!identified && multiple) return false;
  }
  // Older single-display firmware only supports the default display.
  uint32_t select[] = {28, 0, kSelect, 4, 0, display, 0};
  const bool selected = mailbox_.call(select) && answered(select + 2, kSelect, 4);
  return selected || !multiple;
}

bool HdmiScanout::panel(DaveosHdmiPanel& out) {
  available_ = false;
  uint32_t memory[] = {32, 0, kGetVcMemory, 8, 0, 0, 0, 0};
  if (!mailbox_.call(memory) || !answered(memory + 2, kGetVcMemory, 8)) return false;
  const uintptr_t start = physical(memory[5]), end = start + memory[6];
  if (!reserved(start, end) || !select_hdmi0()) return false;
  if (start != vc_start_ || end != vc_end_) pixels_ = nullptr;
  vc_start_ = start;
  vc_end_ = end;

  uint32_t size[] = {32, 0, kSize, 8, 0, 0, 0, 0};
  if (mailbox_.call(size) && answered(size + 2, kSize, 8)) {
    out.width = size[5];
    out.height = size[6];
  }
  for (uint32_t i = 0; i < 2; ++i) {
    uint32_t block[40] = {160, 0, kGetEdid, 136, 0, i};
    if (!mailbox_.call(block) || !answered(block + 2, kGetEdid, 136) ||
        block[5] != i || block[6] != 0) break;
    std::memcpy(out.edid[i], block + 7, 128);
    if (out.edid[0][126] == 0) break;
  }
  available_ = true;
  return true;
}

bool HdmiScanout::release() {
  // Invalidate the CPU target *before* asking the firmware to release it.
  // A timeout cannot prove that the old address is still usable.
  pixels_ = nullptr;
  if (!allocated_) return true;
  uint32_t msg[] = {24, 0, kRelease, 0, 0, 0};
  if (!mailbox_.call(msg) || !answered(msg + 2, kRelease, 0)) return false;
  allocated_ = false;
  return true;
}

bool HdmiScanout::acquire(const DaveosRamfbConfig& mode, bool adopt) {
  // ALLOCATE must precede GET_PITCH. The two templates contain only kernel
  // tags; the daemon can supply dimensions, never a property list or address.
  uint32_t current[] = {
      100, 0, kSize, 8, 0, 0, 0, kDepth, 4, 0, 0, kOrder, 4, 0, 0,
      kAllocate, 8, 4, 4096, 0, kPitch, 4, 0, 0, 0};
  uint32_t change[] = {
      140, 0, kSetSize, 8, 0, mode.width, mode.height,
      kSetVirtual, 8, 0, mode.width, mode.height,
      kSetDepth, 4, 0, 32, kSetOrder, 4, 0, 0,
      kSetOffset, 8, 0, 0, 0, kAllocate, 8, 4, 4096, 0, kPitch, 4, 0, 0, 0};
  allocated_ = true;  // Even a partially rejected batch may have allocated.
  if (adopt) {
    if (!mailbox_.call(current) || !answered(current + 2, kSize, 8) ||
        !answered(current + 7, kDepth, 4) || !answered(current + 11, kOrder, 4) ||
        current[5] != mode.width || current[6] != mode.height ||
        current[10] != 32 || current[14] != 0) return false;
  } else {
    if (!mailbox_.call(change) || !answered(change + 2, kSetSize, 8) ||
        !answered(change + 7, kSetVirtual, 8) || !answered(change + 12, kSetDepth, 4) ||
        !answered(change + 16, kSetOrder, 4) || !answered(change + 20, kSetOffset, 8) ||
        change[5] != mode.width || change[6] != mode.height ||
        change[10] != mode.width || change[11] != mode.height ||
        change[15] != 32 || change[19] != 0 || change[23] || change[24]) return false;
  }
  const auto* allocation = adopt ? current + 15 : change + 25;
  if (!answered(allocation, kAllocate, 8) || !answered(allocation + 5, kPitch, 4)) {
    return false;
  }
  const uintptr_t base = physical(allocation[3]);
  const uint32_t bytes = allocation[4], pitch = allocation[8];
  if (!fits(vc_start_, vc_end_, base, bytes, pitch, mode)) return false;
  pixels_ = reinterpret_cast<uint8_t*>(phys_to_virt(base));
  pitch_ = pitch;
  width_ = mode.width;
  height_ = mode.height;
  return true;
}

void HdmiScanout::start_audio() {
#if DAVEOS_CONFIG_SOUND
  // Framebuffer dimensions do not set HDMI timing. MAI stays with the
  // physical display across daemon restarts; it measures the clock if absent.
  if (audio_started_) return;
  uint32_t hz = 0;
  constexpr uint32_t timing_ids[] = {kHdmi0, 0, 7};
  for (uint32_t id : timing_ids) {
    uint32_t timing[15] = {60, 0, kGetTiming, 36, 0, id};
    if (mailbox_.call(timing) && answered(timing + 2, kGetTiming, 36) &&
        timing[6] >= 25000 && timing[6] <= 600000) {
      hz = timing[6] * 1000;
      break;
    }
  }
  audio_started_ = daveos_hdmi_pcm_start(hz) == 0;
  if (!audio_started_) printf("hdmi: HDMI audio did not start\n");
#endif
}

KResult<int64_t> HdmiScanout::configure(const DaveosRamfbConfig& mode,
                                        bool announced) {
  if (!available_) return int64_t{DAVEOS_RAMFB_MEMORY};
  if (pixels_ && width_ == mode.width && height_ == mode.height) {
    return int64_t{DAVEOS_RAMFB_SCANOUT};
  }
  const bool had = pixels_ != nullptr;
  const DaveosRamfbConfig old{width_, height_, pitch_};
  if ((!had && !allocated_ && acquire(mode, true)) || (release() && acquire(mode, false))) {
    if (!had) start_audio();
    return int64_t{DAVEOS_RAMFB_SCANOUT};
  }
  if (had && announced && release() && acquire(old, false)) {
    return kerr_t<int64_t>(KError::Notsup);  // Repaint the restored surface.
  }
  // No live physical buffer. Keep the service usable and report memory-only
  // rather than retaining a stale address after a failed firmware command.
  printf("hdmi: HDMI0 scanout unavailable; using memory surface\n");
  return int64_t{DAVEOS_RAMFB_MEMORY};
}

KResult<int64_t> HdmiScanout::upload(const DaveosRamfbConfig& mode,
                                    const DaveosRamfbUpload& part) const {
  if (!pixels_ || width_ != mode.width || height_ != mode.height ||
      part.src > UINTPTR_MAX - part.bytes) return kerr_t<int64_t>(KError::Inval);
  // The common endpoint checks the logical range. Map it row by row if
  // firmware and daemon disagree about padding; never copy into the next row.
  size_t done = 0;
  while (done < part.bytes) {
    const size_t offset = part.offset + done;
    const size_t y = offset / mode.stride, x = offset % mode.stride;
    const size_t left = part.bytes - done;
    const size_t step = pitch_ == mode.stride ? left : std::min<size_t>(left, mode.stride - x);
    if (x < pitch_) {
      const size_t n = pitch_ == mode.stride ? step : std::min<size_t>(step, pitch_ - x);
      auto* dst = pixels_ + y * pitch_ + x;
      if (!UAccess::copyin(dst, part.src + done, n)) return kerr_t<int64_t>(KError::Fault);
      cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), n);
    }
    done += step;
  }
  return int64_t{0};
}

KResult<int64_t> HdmiScanout::upload_rect(
    const DaveosRamfbConfig& mode, const DaveosRamfbUploadRect& rect) const {
  if (!pixels_ || width_ != mode.width || height_ != mode.height ||
      !rect.width || !rect.height || rect.x >= mode.width ||
      rect.y >= mode.height || rect.width > mode.width - rect.x ||
      rect.height > mode.height - rect.y) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const size_t row_bytes = static_cast<size_t>(rect.width) * 4u;
  if (rect.src_stride < row_bytes) return kerr_t<int64_t>(KError::Inval);
  const size_t span =
      static_cast<size_t>(rect.height - 1u) * rect.src_stride + row_bytes;
  if (rect.src > UINTPTR_MAX - span) return kerr_t<int64_t>(KError::Inval);
  const size_t x_off = static_cast<size_t>(rect.x) * 4u;
  if (x_off >= pitch_) return int64_t{0};
  const size_t copy_bytes = std::min(row_bytes, pitch_ - x_off);
  if (rect.x == 0 && copy_bytes == pitch_ && rect.src_stride == pitch_) {
    const size_t total = pitch_ * rect.height;
    auto* dst = pixels_ + static_cast<size_t>(rect.y) * pitch_;
    if (!UAccess::copyin(dst, rect.src, total)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), total);
    return int64_t{0};
  }
  for (uint32_t row = 0; row < rect.height; ++row) {
    auto* dst = pixels_ + static_cast<size_t>(rect.y + row) * pitch_ + x_off;
    const uintptr_t src =
        rect.src + static_cast<size_t>(row) * rect.src_stride;
    if (!UAccess::copyin(dst, src, copy_bytes)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), copy_bytes);
  }
  return int64_t{0};
}
#endif
