/*
 * Loadable HDMI driver. /dev/fb0 is a byte-addressable surface (fb_abi.h).
 *
 * Raspberry Pi 4 (BCM2711): the firmware owns HDMI0, the micro-HDMI jack
 * next to the USB-C power connector. This driver asks the VideoCore
 * property mailbox at 0xfe00b880 for that scanout and, when a mode change
 * is requested, programs it with the same mailbox. HDMI1 is not used.
 *
 * Raspberry Pi 5 (BCM2712): the mailbox can hand back the buffer the
 * firmware is already scanning out. Programming the HVS, the pixel valve,
 * and the HDMI PHY is not done yet. program_pipeline() is that step.
 *
 * Under QEMU virt, when the run has -device ramfb, the driver finds
 * fw_cfg "etc/ramfb" and hands the device a contiguous scanout it owns.
 * That is the host window (-display cocoa). Without ramfb the surface is
 * plain memory.
 *
 * The module is not linked into the kernel image. insmod
 * /lib/modules/hdmi.ko on a machine that wants the device.
 */
#include "bcm2712_hdmi.h"
#include "daveos_syscalls.h"
#include "fb_abi.h"
#include "kmod_api.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint32_t kPage = 4096;
constexpr uint32_t kDefaultWidth = 640;
constexpr uint32_t kDefaultHeight = 480;
constexpr uint32_t kMaxWidth = 4096;
constexpr uint32_t kMaxHeight = 2160;
/* Enough for 4096x2160 XRGB (stride 16384 → 8640 pages). Init still starts
 * at 640x480; fbterm modesets up through ramfb. */
constexpr uint32_t kMaxPages = 8640;
constexpr uint32_t kCacheLine = 64;
constexpr uint32_t kMboxChan = 8;
constexpr uint32_t kMboxFull = 0x80000000u;
constexpr uint32_t kMboxEmpty = 0x40000000u;
constexpr uint32_t kMboxRequest = 0;
constexpr uint32_t kMboxSuccess = 0x80000000u;
constexpr uint32_t kTagFirmware = 0x00000001u;
constexpr uint32_t kTagGetEdidBlock = 0x00030020u;
constexpr uint32_t kTagAllocate = 0x00040001u;
constexpr uint32_t kTagGetPhys = 0x00040003u;
constexpr uint32_t kTagGetDepth = 0x00040005u;
constexpr uint32_t kTagGetOrder = 0x00040006u;
constexpr uint32_t kTagGetPitch = 0x00040008u;
constexpr uint32_t kTagGetOverscan = 0x0004000au;
constexpr uint32_t kTagRelease = 0x00048001u;
constexpr uint32_t kTagSetPhys = 0x00048003u;
constexpr uint32_t kTagSetVirt = 0x00048004u;
constexpr uint32_t kTagSetDepth = 0x00048005u;
constexpr uint32_t kTagSetOrder = 0x00048006u;
constexpr uint32_t kTagSetOffset = 0x00048009u;
constexpr uint32_t kTagSetOverscan = 0x0004800au;
constexpr uint32_t kTagGetClockRate = 0x00030002u;
constexpr uint32_t kTagGetClockMeasured = 0x00030047u;
constexpr uint32_t kTagGetDisplayTiming = 0x00040017u;
/* Firmware clock 9 is PIXEL. Clock 14 is PIXEL_BVB. CTS uses the pixel
 * clock from GET_DISPLAY_TIMING when the firmware reports one. */
constexpr uint32_t kClockPixel = 9u;
constexpr uint32_t kClockPixelBvb = 14u;
constexpr uint32_t kDisplayHdmi0 = 2u;
constexpr uint32_t kTimingFlagDvi = 1u << 9;
constexpr uint32_t kTagGetNumDisplays = 0x00040013u;
constexpr uint32_t kTagGetDisplayId = 0x00040016u;
/* Selects the active display index (0..N-1) for subsequent framebuffer tags. */
constexpr uint32_t kTagSetDisplay = 0x00048013u;
constexpr uintptr_t kBcm2711MboxPhys = 0xfe00b880u;
constexpr uint32_t kPreferredWidth = 1920;
constexpr uint32_t kPreferredHeight = 1080;
constexpr uint32_t kMboxSpins = 1000000;

/*
 * QEMU virt fw_cfg (MMIO at 0x09020000). Only the DMA interface is used.
 * The DMA address register is 8 bytes, big-endian, high word first; the
 * low word starts the transfer. The descriptor is {control, length,
 * address}, all big-endian, and QEMU clears control on success.
 */
constexpr uintptr_t kFwCfgPhys = 0x09020000u;
constexpr uintptr_t kFwCfgDmaReg = 0x10;
constexpr uint32_t kFwKeySignature = 0x0000u;
constexpr uint32_t kFwKeyFileDir = 0x0019u;
constexpr uint32_t kFwDmaError = 0x01u;
constexpr uint32_t kFwDmaRead = 0x02u;
constexpr uint32_t kFwDmaSelect = 0x08u;
constexpr uint32_t kFwDmaWrite = 0x10u;
constexpr uint32_t kFwDirPages = 2;   /* 8 KiB: room for 127 files */
constexpr uint32_t kFwMaxFiles = 127;
constexpr uint32_t kFwSpins = 1000000;
/* DRM_FORMAT_XRGB8888 ('XR24'): the ramfb fourcc for our XRGB8888. */
constexpr uint32_t kFourccXR24 = 0x34325258u;

const Bcm2712HdmiPort kPorts[2] = {BCM2712_HDMI0_INIT, BCM2712_HDMI1_INIT};
const char kHex[] = "0123456789abcdef";

void append(char* dst, size_t cap, size_t* n, const char* s) {
  if (s == nullptr) {
    return;
  }
  while (*s != '\0' && *n + 1 < cap) {
    dst[(*n)++] = *s++;
  }
  dst[*n] = '\0';
}

void append_u(char* dst, size_t cap, size_t* n, uint32_t v) {
  char tmp[16];
  int i = 0;
  if (v == 0) {
    tmp[i++] = '0';
  } else {
    while (v > 0 && i < 16) {
      tmp[i++] = static_cast<char>('0' + (v % 10u));
      v /= 10u;
    }
  }
  while (i > 0 && *n + 1 < cap) {
    dst[(*n)++] = tmp[--i];
  }
  dst[*n] = '\0';
}

void append_u64(char* dst, size_t cap, size_t* n, uint64_t v) {
  char tmp[24];
  int i = 0;
  if (v == 0) {
    tmp[i++] = '0';
  } else {
    while (v > 0 && i < 24) {
      tmp[i++] = static_cast<char>('0' + (v % 10u));
      v /= 10u;
    }
  }
  while (i > 0 && *n + 1 < cap) {
    dst[(*n)++] = tmp[--i];
  }
  dst[*n] = '\0';
}

uint64_t ns_to_ms(uint64_t ns) { return ns / 1000000ull; }

void append_hex(char* dst, size_t cap, size_t* n, uint64_t v) {
  append(dst, cap, n, "0x");
  int shift = 60;
  bool started = false;
  while (shift >= 0) {
    uint32_t digit = static_cast<uint32_t>((v >> shift) & 0xfu);
    if (digit != 0 || started || shift == 0) {
      if (*n + 1 < cap) {
        dst[(*n)++] = kHex[digit];
      }
      started = true;
    }
    shift -= 4;
  }
  dst[*n] = '\0';
}

void log_line(const char* s) { daveos_kmod_log(s); }

void log_hdmi_start(uint64_t start_ns, uint64_t fb_ns) {
  const uint64_t now = daveos_monotonic_ns();
  const uint64_t start_ms = ns_to_ms(now >= start_ns ? now - start_ns : 0);
  const uint64_t fb_ms = ns_to_ms(fb_ns >= start_ns ? fb_ns - start_ns : 0);
  const uint64_t boot_ms = ns_to_ms(daveos_boot_elapsed_ns());
  char line[96];
  size_t n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: start ");
  append_u64(line, sizeof(line), &n, start_ms);
  append(line, sizeof(line), &n, " ms (fb ");
  append_u64(line, sizeof(line), &n, fb_ms);
  append(line, sizeof(line), &n, " ms, at ");
  append_u64(line, sizeof(line), &n, boot_ms);
  append(line, sizeof(line), &n, " ms)\n");
  log_line(line);
}

uint32_t be32(const uint8_t* p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
         (uint32_t)p[3];
}

uint16_t be16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] << 8 | p[1]);
}

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

void put_be64(uint8_t* p, uint64_t v) {
  put_be32(p, static_cast<uint32_t>(v >> 32));
  put_be32(p + 4, static_cast<uint32_t>(v));
}

uint32_t bswap32(uint32_t v) {
  return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* True when the NUL-terminated name at |p| (at most |cap| bytes) is |s|.
 * No libc memcmp or strcmp: the .ko only links what kapi exports. */
bool name_is(const uint8_t* p, size_t cap, const char* s) {
  size_t i = 0;
  for (; s[i] != '\0'; i++) {
    if (i >= cap || p[i] != static_cast<uint8_t>(s[i])) {
      return false;
    }
  }
  return i >= cap || p[i] == '\0';
}

/* Splash colors, XRGB 0x00RRGGBB, left to right. */
const uint32_t kBars[8] = {0x00ffffffu, 0x00ffff00u, 0x0000ffffu,
                           0x0000ff00u, 0x00ff00ffu, 0x00ff0000u,
                           0x000000ffu, 0x00000000u};

bool blob_has(const uint8_t* p, size_t n, const char* s) {
  size_t sl = 0;
  while (s[sl] != '\0') {
    sl++;
  }
  if (sl == 0 || n < sl) {
    return false;
  }
  for (size_t i = 0; i + sl <= n; i++) {
    size_t j = 0;
    while (j < sl && p[i + j] == static_cast<uint8_t>(s[j])) {
      j++;
    }
    if (j == sl) {
      return true;
    }
  }
  return false;
}

/* True when NUL-terminated |cmd| contains |needle|. No libc strstr: the
 * .ko only links what kapi exports. */
bool cmdline_has(const char* cmd, const char* needle) {
  if (cmd == nullptr || needle == nullptr || needle[0] == '\0') {
    return false;
  }
  size_t n = 0;
  while (cmd[n] != '\0') {
    n++;
  }
  return blob_has(reinterpret_cast<const uint8_t*>(cmd), n, needle);
}

/*
 * The QEMU virt devicetree does not contain this string. Touching the
 * BCM2712 window on that machine would be an unmapped read.
 */
bool dtb_is_bcm2712() {
  uintptr_t pa = daveos_boot_dtb_pa();
  if (pa == 0) {
    return false;
  }
  const auto* dtb =
      reinterpret_cast<const uint8_t*>(daveos_phys_to_virt(pa));
  if (be32(dtb) != 0xd00dfeedu) {
    return false;
  }
  uint32_t total = be32(dtb + 4);
  if (total < 16 || total > (2u * 1024u * 1024u)) {
    return false;
  }
  return blob_has(dtb, total, "brcm,bcm2712");
}

bool dtb_is_bcm2711() {
  uintptr_t pa = daveos_boot_dtb_pa();
  if (pa == 0) {
    return false;
  }
  const auto* dtb =
      reinterpret_cast<const uint8_t*>(daveos_phys_to_virt(pa));
  if (be32(dtb) != 0xd00dfeedu) {
    return false;
  }
  uint32_t total = be32(dtb + 4);
  if (total < 16 || total > (2u * 1024u * 1024u)) {
    return false;
  }
  return blob_has(dtb, total, "brcm,bcm2711") ||
         blob_has(dtb, total, "raspberrypi,4-model-b");
}

size_t frame_bytes(uint32_t width, uint32_t height, uint32_t* stride) {
  uint32_t s = (width * 4u + 63u) & ~63u;
  *stride = s;
  return static_cast<size_t>(s) * static_cast<size_t>(height);
}

struct Mode {
  uint32_t width;
  uint32_t height;
  uint32_t refresh_millihz;
  uint32_t format;
  uint32_t port;
};

struct Fb {
  /* No constructor: a .ko does not run static initializers. BSS is zero,
   * and init() fills in the rest. */
  uint32_t width_;
  uint32_t height_;
  uint32_t stride_;
  uint32_t bpp_;
  uint32_t format_;
  uint32_t port_;
  uint32_t flags_;
  uint32_t display_width_;
  uint32_t display_height_;
  size_t size_;
  size_t capacity_;
  uint8_t* base_; /* contiguous scanout, or null when the surface is paged */
  uint8_t** pages_;
  uint32_t npages_;
  bool firmware_;
  void* mbox_page_;
  volatile uint32_t* mbox_regs_;
  Mode pending_;
  bool have_pending_;
  /* QEMU ramfb. ramfb_ is the contiguous scanout this module owns; the
   * fw_cfg pages are the DMA descriptor and scratch (fw_dma_) and the file
   * directory (fw_dir_). All are freed by shutdown(). */
  volatile uint8_t* fwcfg_;
  uint8_t* fw_dma_;
  uint8_t* fw_dir_;
  uint8_t* ramfb_;
  uint32_t ramfb_pages_;
  uint16_t ramfb_sel_;
  uint32_t display_num_;

  int init();
  void shutdown();
  void log_geometry() const;

  [[nodiscard]] unsigned long long size() const { return size_; }
  long read(void* buf, unsigned long len, unsigned long long pos);
  long write(const void* buf, unsigned long len, unsigned long long pos);
  long ioctl(unsigned long req, unsigned long long arg);
  bool mbox_get_pixel_clock(uint32_t* hz);
  bool mbox_get_clock(uint32_t tag, uint32_t id, uint32_t* hz);
  bool mbox_edid_has_audio();
  void mbox_log_edid_cea();
  bool mbox_get_display_timing(uint32_t display, uint32_t* clock_khz,
                               uint32_t* hdisplay, uint32_t* vdisplay,
                               uint32_t* htotal, uint32_t* vtotal,
                               uint32_t* vrefresh, uint32_t* flags);

 private:
  [[nodiscard]] uint8_t* at(size_t pos) const;
  void xfer(size_t pos, uint8_t* buf, size_t n, bool to_fb);
  void dcache(uintptr_t va, size_t n, bool clean);
  bool grow(size_t bytes);
  bool self_check();
  void probe_pi5();
  void probe_pi4();
  bool mbox_init(uintptr_t regs_phys);
  bool mbox_call(uint32_t* msg);
  bool mbox_revision(uint32_t* rev);
  bool mbox_get_num_displays(uint32_t* count);
  bool mbox_get_display_id(uint32_t disp, uint32_t* id);
  bool mbox_set_display(uint32_t disp);
  bool mbox_get_physical_wh(uint32_t* w, uint32_t* h);
  bool mbox_get_edid_preferred(uint32_t* w, uint32_t* h);
  bool mbox_get_edid_block(uint32_t block, uint8_t* out);
  bool mbox_edid_supports(uint32_t w, uint32_t h);
  bool adopt_firmware_buffer(bool gpu_bus);
  bool mailbox_program(uint32_t width, uint32_t height);
  bool mailbox_set_mode(uint32_t width, uint32_t height);
  bool take_firmware_buffer(uint32_t width, uint32_t height, uint32_t depth,
                            uint32_t order, uint32_t pitch, uint32_t base,
                            uint32_t bytes, bool gpu_bus);
  bool probe_ramfb();
  bool fwcfg_dma(uint32_t control, uint8_t* buf, uint32_t len);
  bool ramfb_program(uint64_t fb_pa, uint32_t width, uint32_t height,
                     uint32_t stride);
  bool ramfb_modeset(uint32_t width, uint32_t height);
  void release_ramfb();
  void release_fw_cfg();
  void paint_bars();
  void free_pages();
  long set_mode(const DaveosFbMode& mode);
  long fill(const DaveosFbFill& rect);
  long blit(const DaveosFbBlit& req);
  /* HVS display list, pixel-valve timing, HDMI PHY. Returns false until
   * that sequence is written. The mailbox scanout path does not call it. */
  bool program_pipeline() const;
};

uint8_t* Fb::at(size_t pos) const {
  if (base_ != nullptr) {
    return base_ + pos;
  }
  return pages_[pos / kPage] + (pos % kPage);
}

void Fb::dcache(uintptr_t va, size_t n, bool clean) {
  if (n == 0) {
    return;
  }
  if (clean) {
    daveos_dcache_clean_range(va, n);
  } else {
    daveos_dcache_invalidate_range(va, n);
  }
}

void Fb::xfer(size_t pos, uint8_t* buf, size_t n, bool to_fb) {
  size_t done = 0;
  while (done < n) {
    size_t page_off = (pos + done) % kPage;
    size_t chunk = kPage - page_off;
    if (chunk > n - done) {
      chunk = n - done;
    }
    uint8_t* p = at(pos + done);
    if (to_fb) {
      memcpy(p, buf + done, chunk);
      if (firmware_) {
        dcache(reinterpret_cast<uintptr_t>(p), chunk, true);
      }
    } else {
      if (firmware_) {
        dcache(reinterpret_cast<uintptr_t>(p), chunk, false);
      }
      memcpy(buf + done, p, chunk);
    }
    done += chunk;
  }
}

bool Fb::grow(size_t bytes) {
  if (firmware_) {
    return bytes <= capacity_;
  }
  uint32_t need = static_cast<uint32_t>((bytes + kPage - 1u) / kPage);
  if (need <= npages_) {
    return true;
  }
  if (need > kMaxPages) {
    return false;
  }
  auto** neu = static_cast<uint8_t**>(daveos_malloc(need * sizeof(uint8_t*)));
  if (neu == nullptr) {
    return false;
  }
  memset(neu, 0, need * sizeof(uint8_t*));
  for (uint32_t i = 0; i < npages_; i++) {
    neu[i] = pages_[i];
  }
  for (uint32_t i = npages_; i < need; i++) {
    void* page = daveos_pmm_alloc();
    if (page == nullptr) {
      for (uint32_t j = npages_; j < i; j++) {
        daveos_pmm_free(neu[j]);
      }
      daveos_free(neu);
      return false;
    }
    neu[i] = static_cast<uint8_t*>(page);
  }
  daveos_free(pages_);
  pages_ = neu;
  npages_ = need;
  capacity_ = static_cast<size_t>(npages_) * kPage;
  return true;
}

void Fb::free_pages() {
  if (!firmware_) {
    for (uint32_t i = 0; i < npages_; i++) {
      if (pages_[i] != nullptr) {
        daveos_pmm_free(pages_[i]);
      }
    }
  }
  daveos_free(pages_);
  pages_ = nullptr;
  npages_ = 0;
}

bool Fb::self_check() {
  uint32_t pix = 0x11223344u;
  if (write(&pix, sizeof(pix), 0) != static_cast<long>(sizeof(pix))) {
    return false;
  }
  uint32_t got = 0;
  if (read(&got, sizeof(got), 0) != static_cast<long>(sizeof(got)) ||
      got != pix) {
    return false;
  }
  uint32_t zero = 0;
  return write(&zero, sizeof(zero), 0) == static_cast<long>(sizeof(zero));
}

bool Fb::mbox_init(uintptr_t regs_phys) {
  /* The property buffer has to sit in the low 1 GiB. The VideoCore still
   * receives that buffer through the 0xC0000000 alias. Framebuffer
   * addresses inside the reply are plain ARM physical addresses. */
  void* found = daveos_pmm_alloc_below(0x40000000ull);
  if (found == nullptr) {
    return false;
  }
  mbox_page_ = found;
  mbox_regs_ = reinterpret_cast<volatile uint32_t*>(
      daveos_phys_to_virt(regs_phys));
  return true;
}

bool Fb::mbox_call(uint32_t* msg) {
  if (mbox_regs_ == nullptr || mbox_page_ == nullptr) {
    return false;
  }
  uintptr_t va = reinterpret_cast<uintptr_t>(msg);
  uintptr_t pa = daveos_virt_to_phys(va);
  if ((va & 0xfu) != 0 || pa >= 0x40000000ull) {
    return false;
  }
  uint32_t bus = static_cast<uint32_t>(pa) | 0xC0000000u;
  dcache(va, kPage, true);
  uint32_t word = (bus & ~0xfu) | kMboxChan;

  bool wrote = false;
  for (uint32_t i = 0; i < kMboxSpins; i++) {
    if ((mbox_regs_[0x38 / 4] & kMboxFull) == 0) {
      mbox_regs_[0x20 / 4] = word;
      daveos_memory_barrier();
      wrote = true;
      break;
    }
  }
  if (!wrote) {
    return false;
  }
  for (uint32_t i = 0; i < kMboxSpins; i++) {
    daveos_memory_barrier();
    if ((mbox_regs_[0x18 / 4] & kMboxEmpty) != 0) {
      continue;
    }
    uint32_t got = mbox_regs_[0];
    if ((got & 0xfu) == kMboxChan && (got & ~0xfu) == (bus & ~0xfu)) {
      dcache(va, kPage, false);
      return msg[1] == kMboxSuccess;
    }
  }
  return false;
}

bool Fb::mbox_revision(uint32_t* rev) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 7 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagFirmware;
  msg[3] = 4;
  msg[4] = 0;
  msg[5] = 0;
  msg[6] = 0;
  if (!mbox_call(msg)) {
    return false;
  }
  *rev = msg[5];
  return true;
}

bool Fb::mbox_get_num_displays(uint32_t* count) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 7 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetNumDisplays;
  msg[3] = 4;
  msg[4] = 0;
  if (!mbox_call(msg)) {
    return false;
  }
  *count = msg[5];
  return true;
}

bool Fb::mbox_get_display_id(uint32_t disp, uint32_t* id) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 7 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetDisplayId;
  msg[3] = 4;
  msg[4] = 0;
  msg[5] = disp;
  if (!mbox_call(msg)) {
    return false;
  }
  *id = msg[5];
  return true;
}

bool Fb::mbox_set_display(uint32_t disp) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 7 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagSetDisplay;
  msg[3] = 4;
  msg[4] = 0;
  msg[5] = disp;
  return mbox_call(msg);
}

bool Fb::mbox_get_pixel_clock(uint32_t* hz) {
  if (mbox_page_ == nullptr || hz == nullptr) {
    return false;
  }
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 8 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetClockRate;
  msg[3] = 8;
  msg[4] = 4;
  msg[5] = kClockPixel;
  msg[6] = 0;
  if (!mbox_call(msg) || msg[6] == 0) {
    return false;
  }
  *hz = msg[6];
  return true;
}

bool Fb::mbox_get_clock(uint32_t tag, uint32_t id, uint32_t* hz) {
  if (mbox_page_ == nullptr || hz == nullptr) {
    return false;
  }
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 8 * 4;
  msg[1] = kMboxRequest;
  msg[2] = tag;
  msg[3] = 8;
  msg[4] = 4;
  msg[5] = id;
  msg[6] = 0;
  if (!mbox_call(msg) || msg[6] == 0) {
    return false;
  }
  *hz = msg[6];
  return true;
}

bool Fb::mbox_get_display_timing(uint32_t display, uint32_t* clock_khz,
                                 uint32_t* hdisplay, uint32_t* vdisplay,
                                 uint32_t* htotal, uint32_t* vtotal,
                                 uint32_t* vrefresh, uint32_t* flags) {
  if (mbox_page_ == nullptr || clock_khz == nullptr) {
    return false;
  }
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  /* struct set_timings is 36 bytes; HDMI0 is firmware display 2.
   * Linux submits req_resp_size 0. */
  msg[0] = 15 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetDisplayTiming;
  msg[3] = 36;
  msg[4] = 0;
  msg[14] = 0;
  auto* payload = reinterpret_cast<uint8_t*>(&msg[5]);
  payload[0] = static_cast<uint8_t>(display);
  const bool called = mbox_call(msg);
  const uint32_t tag_ok = msg[4] & 0x80000000u;
  {
    char line[160];
    size_t n = 0;
    append(line, sizeof(line), &n, "hdmi: get_timing disp ");
    append_u(line, sizeof(line), &n, display);
    append(line, sizeof(line), &n, called ? " mbox ok" : " mbox fail");
    append(line, sizeof(line), &n, " tag ");
    append_hex(line, sizeof(line), &n, msg[4]);
    append(line, sizeof(line), &n, " raw ");
    append_hex(line, sizeof(line), &n, msg[5]);
    append(line, sizeof(line), &n, " ");
    append_hex(line, sizeof(line), &n, msg[6]);
    append(line, sizeof(line), &n, " ");
    append_hex(line, sizeof(line), &n, msg[7]);
    append(line, sizeof(line), &n, " ");
    append_hex(line, sizeof(line), &n, msg[8]);
    append(line, sizeof(line), &n, " ");
    append_hex(line, sizeof(line), &n, msg[9]);
    append(line, sizeof(line), &n, "\n");
    daveos_kmod_log(line);
  }
  if (!called || tag_ok == 0) {
    return false;
  }
  const uint32_t khz = msg[6];
  if (khz == 0) {
    return false;
  }
  *clock_khz = khz;
  if (hdisplay != nullptr) {
    *hdisplay = msg[7] & 0xffffu;
  }
  if (htotal != nullptr) {
    *htotal = msg[8] >> 16;
  }
  if (vdisplay != nullptr) {
    *vdisplay = msg[9] >> 16;
  }
  if (vtotal != nullptr) {
    *vtotal = msg[11] & 0xffffu;
  }
  if (vrefresh != nullptr) {
    *vrefresh = msg[12] & 0xffffu;
  }
  if (flags != nullptr) {
    *flags = msg[13];
  }
  return true;
}

bool Fb::mbox_get_physical_wh(uint32_t* w, uint32_t* h) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 8 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetPhys;
  msg[3] = 8;
  msg[4] = 0;
  if (!mbox_call(msg) || msg[5] == 0 || msg[6] == 0) {
    return false;
  }
  *w = msg[5];
  *h = msg[6];
  return true;
}

bool Fb::mbox_get_edid_block(uint32_t block, uint8_t* out) {
  if (out == nullptr || mbox_page_ == nullptr) {
    return false;
  }
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 40 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetEdidBlock;
  msg[3] = 136;
  msg[4] = 0;
  msg[5] = block;
  msg[6] = 0; /* status */
  if (!mbox_call(msg) || msg[6] != 0) {
    return false;
  }
  memcpy(out, &msg[7], 128);
  return true;
}

bool edid_dtd_size(const uint8_t* dtd, uint32_t* w, uint32_t* h) {
  const uint16_t pclk =
      static_cast<uint16_t>(dtd[0] | (static_cast<uint16_t>(dtd[1]) << 8));
  if (pclk == 0) {
    return false;
  }
  const uint32_t ha =
      static_cast<uint32_t>(dtd[2]) | (static_cast<uint32_t>(dtd[4] & 0xf0u) << 4);
  const uint32_t va =
      static_cast<uint32_t>(dtd[5]) | (static_cast<uint32_t>(dtd[7] & 0xf0u) << 4);
  if (ha < 640 || va < 480 || ha > 8192 || va > 8192) {
    return false;
  }
  *w = ha;
  *h = va;
  return true;
}

bool cea_vic_size(uint32_t vic, uint32_t* w, uint32_t* h) {
  switch (vic) {
    case 1:
      *w = 640;
      *h = 480;
      return true;
    case 2:
    case 3:
      *w = 720;
      *h = 480;
      return true;
    case 4:
    case 19:
      *w = 1280;
      *h = 720;
      return true;
    case 5:
    case 16:
    case 20:
    case 31:
    case 32:
    case 33:
    case 34:
      *w = 1920;
      *h = 1080;
      return true;
    case 17:
    case 18:
      *w = 720;
      *h = 576;
      return true;
    case 93:
    case 94:
    case 95:
    case 96:
    case 97:
      *w = 3840;
      *h = 2160;
      return true;
    case 98:
    case 99:
    case 100:
    case 101:
    case 102:
      *w = 4096;
      *h = 2160;
      return true;
    default:
      return false;
  }
}

bool edid_block_has_dtd(const uint8_t* edid, uint32_t start, uint32_t w,
                        uint32_t h) {
  for (uint32_t off = start; off + 18 <= 126; off += 18) {
    uint32_t dw = 0, dh = 0;
    if (edid_dtd_size(edid + off, &dw, &dh) && dw == w && dh == h) {
      return true;
    }
  }
  return false;
}

bool Fb::mbox_edid_supports(uint32_t w, uint32_t h) {
  uint8_t edid[128];
  if (!mbox_get_edid_block(0, edid)) {
    return false;
  }
  static const uint8_t kEdidHdr[8] = {0x00, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0x00};
  for (int i = 0; i < 8; i++) {
    if (edid[i] != kEdidHdr[i]) {
      return false;
    }
  }
  uint8_t sum = 0;
  for (int i = 0; i < 128; i++) {
    sum = static_cast<uint8_t>(sum + edid[i]);
  }
  if (sum != 0) {
    return false;
  }
  if (edid_block_has_dtd(edid, 54, w, h)) {
    return true;
  }
  if (edid[126] == 0 || !mbox_get_edid_block(1, edid) || edid[0] != 0x02) {
    return false;
  }
  const uint32_t end = edid[2] >= 4 && edid[2] <= 127 ? edid[2] : 4;
  for (uint32_t off = 4; off < end;) {
    const uint32_t len = edid[off] & 0x1fu;
    if (off + 1u + len > end) {
      break;
    }
    if ((edid[off] >> 5) == 2u) {
      for (uint32_t i = 0; i < len; i++) {
        uint32_t vw = 0, vh = 0;
        if (cea_vic_size(edid[off + 1u + i] & 0x7fu, &vw, &vh) && vw == w &&
            vh == h) {
          return true;
        }
      }
    }
    off += 1u + len;
  }
  return edid_block_has_dtd(edid, end, w, h);
}

bool Fb::mbox_get_edid_preferred(uint32_t* w, uint32_t* h) {
  uint8_t block[128];
  if (!mbox_get_edid_block(0, block)) {
    return false;
  }
  const auto* edid = block;
  static const uint8_t kEdidHdr[8] = {0x00, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0x00};
  for (int i = 0; i < 8; i++) {
    if (edid[i] != kEdidHdr[i]) {
      return false;
    }
  }
  uint8_t sum = 0;
  for (int i = 0; i < 128; i++) {
    sum = static_cast<uint8_t>(sum + edid[i]);
  }
  if (sum != 0) {
    return false;
  }
  /* Detailed Timing Descriptors at 54, 72, 90, 108; DTD #1 is native mode. */
  for (int off = 54; off <= 108; off += 18) {
    uint16_t pclk =
        static_cast<uint16_t>(edid[off] | (static_cast<uint16_t>(edid[off + 1]) << 8));
    if (pclk == 0) {
      continue;
    }
    uint32_t ha = static_cast<uint32_t>(edid[off + 2]) |
                  (static_cast<uint32_t>(edid[off + 4] & 0xf0u) << 4);
    uint32_t va = static_cast<uint32_t>(edid[off + 5]) |
                  (static_cast<uint32_t>(edid[off + 7] & 0xf0u) << 4);
    if (ha >= 640 && va >= 480 && ha <= 8192 && va <= 8192) {
      *w = ha;
      *h = va;
      return true;
    }
  }
  return false;
}

bool Fb::mbox_edid_has_audio() {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 40 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetEdidBlock;
  msg[3] = 136;
  msg[4] = 0;
  msg[5] = 1; /* CEA extension */
  msg[6] = 0;
  if (!mbox_call(msg) || msg[6] != 0) {
    return false;
  }
  const auto* edid = reinterpret_cast<const uint8_t*>(&msg[7]);
  if (edid[0] != 0x02) {
    return false;
  }
  if ((edid[3] & 0x40u) != 0) {
    return true;
  }
  const uint32_t end = edid[2] >= 4 && edid[2] <= 127 ? edid[2] : 4;
  for (uint32_t off = 4; off < end;) {
    const uint32_t len = edid[off] & 0x1fu;
    if (off + 1u + len > end) {
      break;
    }
    if ((edid[off] >> 5) == 1u) {
      for (uint32_t i = 0; i + 3u <= len; i += 3u) {
        if (((edid[off + 1u + i] >> 3) & 0xfu) == 1u) {
          return true;
        }
      }
    }
    off += 1u + len;
  }
  return false;
}

void Fb::mbox_log_edid_cea() {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 40 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetEdidBlock;
  msg[3] = 136;
  msg[4] = 0;
  msg[5] = 1; /* CEA extension */
  msg[6] = 0;
  if (!mbox_call(msg) || msg[6] != 0) {
    daveos_kmod_log("hdmi: edid cea block missing\n");
    return;
  }
  const auto* edid = reinterpret_cast<const uint8_t*>(&msg[7]);
  if (edid[0] != 0x02) {
    daveos_kmod_log("hdmi: edid cea block missing\n");
    return;
  }
  char line[160];
  size_t n = 0;
  append(line, sizeof(line), &n, "hdmi: edid cea vics");
  const uint32_t end = edid[2] >= 4 && edid[2] <= 127 ? edid[2] : 4;
  uint32_t nvics = 0;
  for (uint32_t off = 4; off < end;) {
    const uint32_t len = edid[off] & 0x1fu;
    if (off + 1u + len > end) {
      break;
    }
    if ((edid[off] >> 5) == 2u) {
      for (uint32_t i = 0; i < len && nvics < 16u; i++) {
        append(line, sizeof(line), &n, " ");
        append_u(line, sizeof(line), &n, edid[off + 1u + i] & 0x7fu);
        nvics++;
      }
    }
    off += 1u + len;
  }
  if (nvics == 0) {
    append(line, sizeof(line), &n, " none");
  }
  append(line, sizeof(line), &n, "\n");
  daveos_kmod_log(line);
}

bool Fb::take_firmware_buffer(uint32_t width, uint32_t height, uint32_t depth,
                              uint32_t order, uint32_t pitch, uint32_t base,
                              uint32_t bytes, bool gpu_bus) {
  /* The property channel returns a GPU bus address on the Pi 4. The
   * 0xC0000000 alias covers the first 1 GiB; a plain ARM address is left
   * alone. Pi 5 replies are already ARM physical. */
  if (gpu_bus && (base & 0xC0000000u) == 0xC0000000u) {
    base &= 0x3FFFFFFFu;
  }
  display_width_ = width;
  display_height_ = height;
  if (width == 0 || height == 0 || width > 8192 || height > 8192 ||
      pitch == 0 || pitch > 65536 || bytes < pitch || base == 0 ||
      bytes > (64u * 1024u * 1024u)) {
    return false;
  }
  uint32_t bpp = 0;
  uint32_t format = 0;
  if (depth == 32) {
    bpp = 32;
    format = order == 0 ? DAVEOS_FB_XRGB8888 : DAVEOS_FB_XBGR8888;
  } else if (depth == 16) {
    bpp = 16;
    format = DAVEOS_FB_RGB565;
  } else {
    return false;
  }
  if (pitch < width * (bpp / 8u)) {
    return false;
  }
  size_t span = static_cast<size_t>(pitch) * static_cast<size_t>(height);
  if (span > bytes) {
    span = bytes;
  }
  free_pages();
  base_ = reinterpret_cast<uint8_t*>(daveos_phys_to_virt(base));
  firmware_ = true;
  capacity_ = bytes;
  width_ = width;
  height_ = height;
  stride_ = pitch;
  bpp_ = bpp;
  format_ = format;
  port_ = 0;
  size_ = span;
  flags_ |= DAVEOS_FB_FLAG_SCANOUT;
  return true;
}

bool Fb::adopt_firmware_buffer(bool gpu_bus) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  /* Allocate BEFORE GetPitch so pitch is always valid even when no
   * framebuffer was already allocated by the bootloader. */
  msg[0] = 25 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagGetPhys;
  msg[3] = 8;
  msg[4] = 0;
  msg[7] = kTagGetDepth;
  msg[8] = 4;
  msg[9] = 0;
  msg[11] = kTagGetOrder;
  msg[12] = 4;
  msg[13] = 0;
  msg[15] = kTagAllocate;
  msg[16] = 8;
  msg[17] = 4; /* request length: the alignment word */
  msg[18] = kPage;
  msg[20] = kTagGetPitch;
  msg[21] = 4;
  msg[22] = 0;
  msg[24] = 0;
  if (!mbox_call(msg)) {
    return false;
  }
  return take_firmware_buffer(msg[5], msg[6], msg[10], msg[14], msg[23],
                              msg[18], msg[19], gpu_bus);
}

/* SET physical/virtual size, 32-bit BGR, then allocate. Overscan is disabled
 * in config.txt so we don't risk a firmware rejection inside this batch. */
bool Fb::mailbox_program(uint32_t width, uint32_t height) {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  msg[0] = 35 * 4;
  msg[1] = kMboxRequest;
  msg[2] = kTagSetPhys;
  msg[3] = 8;
  msg[4] = 0;
  msg[5] = width;
  msg[6] = height;
  msg[7] = kTagSetVirt;
  msg[8] = 8;
  msg[9] = 0;
  msg[10] = width;
  msg[11] = height;
  msg[12] = kTagSetDepth;
  msg[13] = 4;
  msg[14] = 0;
  msg[15] = 32;
  msg[16] = kTagSetOrder;
  msg[17] = 4;
  msg[18] = 0;
  msg[19] = 0; /* BGR, which is DAVEOS_FB_XRGB8888 in memory */
  msg[20] = kTagSetOffset;
  msg[21] = 8;
  msg[22] = 0;
  msg[23] = 0;
  msg[24] = 0;
  msg[25] = kTagAllocate;
  msg[26] = 8;
  msg[27] = 0;
  msg[28] = kPage;
  msg[29] = 0;
  msg[30] = kTagGetPitch;
  msg[31] = 4;
  msg[32] = 0;
  msg[33] = 0;
  msg[34] = 0;
  if (!mbox_call(msg)) {
    return false;
  }
  /* The firmware may clamp the request to a mode the panel accepts. */
  return take_firmware_buffer(msg[5], msg[6], msg[15], msg[19], msg[33],
                              msg[28], msg[29], true);
}

bool Fb::mailbox_set_mode(uint32_t width, uint32_t height) {
  if (mbox_page_ == nullptr) {
    return false;
  }
  (void)mbox_set_display(display_num_);
  uint32_t old_w = width_;
  uint32_t old_h = height_;
  bool had = firmware_ && old_w != 0 && old_h != 0;
  if (had) {
    auto* rel = static_cast<uint32_t*>(mbox_page_);
    memset(rel, 0, kPage);
    rel[0] = 6 * 4;
    rel[1] = kMboxRequest;
    rel[2] = kTagRelease;
    rel[3] = 0;
    rel[4] = 0;
    (void)mbox_call(rel);
    firmware_ = false;
    base_ = nullptr;
    flags_ &= ~DAVEOS_FB_FLAG_SCANOUT;
  }
  if (mailbox_program(width, height)) {
    return true;
  }
  /* The release already dropped the old scanout. Put that mode back so
   * /dev/fb0 still addresses a live buffer. */
  if (had && (old_w != width || old_h != height) &&
      mailbox_program(old_w, old_h)) {
    return true;
  }
  if (!firmware_) {
    uint32_t w = had ? old_w : width;
    uint32_t h = had ? old_h : height;
    uint32_t stride = 0;
    size_t bytes = frame_bytes(w, h, &stride);
    if (grow(bytes)) {
      base_ = nullptr;
      width_ = w;
      height_ = h;
      stride_ = stride;
      size_ = bytes;
      bpp_ = 32;
      format_ = DAVEOS_FB_XRGB8888;
    }
  }
  return false;
}

/*
 * One fw_cfg DMA transfer. |buf| must be physically contiguous for |len|
 * bytes and must not overlap the descriptor at fw_dma_[0..16). The control
 * word carries the key in its high 16 bits plus the kFwDma* flags.
 */
bool Fb::fwcfg_dma(uint32_t control, uint8_t* buf, uint32_t len) {
  uint8_t* d = fw_dma_;
  put_be32(d, control);
  put_be32(d + 4, len);
  put_be64(d + 8, daveos_virt_to_phys(reinterpret_cast<uintptr_t>(buf)));
  dcache(reinterpret_cast<uintptr_t>(d), 16, true);
  if ((control & kFwDmaWrite) != 0) {
    dcache(reinterpret_cast<uintptr_t>(buf), len, true);
  }
  uint64_t pa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(d));
  volatile uint32_t* reg =
      reinterpret_cast<volatile uint32_t*>(fwcfg_ + kFwCfgDmaReg);
  /* Device registers are big-endian: store the byte-swapped value. */
  reg[0] = bswap32(static_cast<uint32_t>(pa >> 32));
  daveos_memory_barrier();
  reg[1] = bswap32(static_cast<uint32_t>(pa));
  for (uint32_t i = 0; i < kFwSpins; i++) {
    dcache(reinterpret_cast<uintptr_t>(d), 16, false);
    uint32_t out = be32(d);
    if ((out & kFwDmaError) != 0) {
      return false;
    }
    if (out == 0) {
      if ((control & kFwDmaWrite) == 0) {
        dcache(reinterpret_cast<uintptr_t>(buf), len, false);
      }
      return true;
    }
  }
  return false;
}

/*
 * Find fw_cfg "etc/ramfb" in the file directory. Returns false, and logs why,
 * when the window is not fw_cfg or the file is absent (the QEMU run has no
 * -device ramfb). Touches the fw_cfg window, so only call it off the Pi.
 */
bool Fb::probe_ramfb() {
  fwcfg_ = reinterpret_cast<volatile uint8_t*>(
      daveos_phys_to_virt(static_cast<uintptr_t>(kFwCfgPhys)));
  fw_dma_ = static_cast<uint8_t*>(daveos_pmm_alloc());
  fw_dir_ = static_cast<uint8_t*>(daveos_pmm_alloc_contiguous(kFwDirPages));
  if (fw_dma_ == nullptr || fw_dir_ == nullptr) {
    log_line("hdmi: no pages for fw_cfg; framebuffer stays in memory\n");
    return false;
  }
  uint8_t* sig = fw_dma_ + 128;
  if (!fwcfg_dma(kFwDmaRead | kFwDmaSelect | (kFwKeySignature << 16), sig, 4) ||
      !name_is(sig, 4, "QEMU")) {
    log_line("hdmi: no fw_cfg; framebuffer stays in memory\n");
    return false;
  }
  uint8_t* cnt = fw_dma_ + 192;
  if (!fwcfg_dma(kFwDmaRead | kFwDmaSelect | (kFwKeyFileDir << 16), cnt, 4)) {
    return false;
  }
  uint32_t count = be32(cnt);
  if (count == 0 || count > kFwMaxFiles) {
    return false;
  }
  /* 4-byte count, then 64-byte entries: size, select, reserved, name[56]. */
  if (!fwcfg_dma(kFwDmaRead | kFwDmaSelect | (kFwKeyFileDir << 16), fw_dir_,
                 4 + 64 * count)) {
    return false;
  }
  bool found = false;
  for (uint32_t i = 0; i < count && !found; i++) {
    const uint8_t* e = fw_dir_ + 4 + 64 * i;
    if (name_is(e + 8, 56, "etc/ramfb")) {
      ramfb_sel_ = be16(e + 4);
      found = true;
    }
  }
  if (!found) {
    log_line("hdmi: no fw_cfg etc/ramfb; run QEMU with -device ramfb to see a window\n");
    return false;
  }
  return true;
}

/* Tell the device where the scanout is. RAMFBCfg is 28 big-endian bytes. */
bool Fb::ramfb_program(uint64_t fb_pa, uint32_t width, uint32_t height,
                       uint32_t stride) {
  uint8_t* cfg = fw_dma_ + 64;
  put_be64(cfg, fb_pa);
  put_be32(cfg + 8, kFourccXR24);
  put_be32(cfg + 12, 0);
  put_be32(cfg + 16, width);
  put_be32(cfg + 20, height);
  put_be32(cfg + 24, stride);
  return fwcfg_dma(kFwDmaWrite | kFwDmaSelect |
                       (static_cast<uint32_t>(ramfb_sel_) << 16),
                   cfg, 28);
}

/*
 * Make the ramfb window show a new contiguous scanout of this geometry. The
 * old one is freed only after the device has the new address. The surface
 * switches to firmware_ semantics (cache-clean on write) because the device
 * reads it.
 */
bool Fb::ramfb_modeset(uint32_t width, uint32_t height) {
  uint32_t stride = 0;
  size_t bytes = frame_bytes(width, height, &stride);
  uint32_t pages = static_cast<uint32_t>((bytes + kPage - 1u) / kPage);
  auto* fresh = static_cast<uint8_t*>(daveos_pmm_alloc_contiguous(pages));
  if (fresh == nullptr) {
    return false;
  }
  uint64_t pa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(fresh));
  if (!ramfb_program(pa, width, height, stride)) {
    for (uint32_t i = 0; i < pages; i++) {
      daveos_pmm_free(fresh + static_cast<size_t>(i) * kPage);
    }
    return false;
  }
  release_ramfb();
  if (!firmware_) {
    free_pages();
  }
  ramfb_ = fresh;
  ramfb_pages_ = pages;
  base_ = fresh;
  firmware_ = true;
  capacity_ = static_cast<size_t>(pages) * kPage;
  width_ = width;
  height_ = height;
  stride_ = stride;
  bpp_ = 32;
  format_ = DAVEOS_FB_XRGB8888;
  size_ = bytes;
  flags_ |= DAVEOS_FB_FLAG_SCANOUT | DAVEOS_FB_FLAG_RAMFB;
  return true;
}

void Fb::release_ramfb() {
  if (ramfb_ == nullptr) {
    return;
  }
  for (uint32_t i = 0; i < ramfb_pages_; i++) {
    daveos_pmm_free(ramfb_ + static_cast<size_t>(i) * kPage);
  }
  ramfb_ = nullptr;
  ramfb_pages_ = 0;
}

void Fb::release_fw_cfg() {
  if (fw_dma_ != nullptr) {
    daveos_pmm_free(fw_dma_);
    fw_dma_ = nullptr;
  }
  if (fw_dir_ != nullptr) {
    for (uint32_t i = 0; i < kFwDirPages; i++) {
      daveos_pmm_free(fw_dir_ + static_cast<size_t>(i) * kPage);
    }
    fw_dir_ = nullptr;
  }
  fwcfg_ = nullptr;
}

/* Eight color bars, so the window shows the module is live. The bars do
 * not change down the screen, so the row is filled once and copied. */
void Fb::paint_bars() {
  const uint64_t t0 = daveos_monotonic_ns();
  static uint8_t row[kMaxWidth * 4u];
  auto* px = reinterpret_cast<uint32_t*>(row);
  for (uint32_t x = 0; x < width_; x++) {
    px[x] = kBars[(x * 8u) / width_];
  }
  const size_t row_bytes = static_cast<size_t>(width_) * 4u;
  for (uint32_t y = 0; y < height_; y++) {
    xfer(static_cast<size_t>(y) * stride_, row, row_bytes, true);
  }
  const uint64_t ms = ns_to_ms(daveos_monotonic_ns() - t0);
  char line[64];
  size_t n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: paint ");
  append_u64(line, sizeof(line), &n, ms);
  append(line, sizeof(line), &n, " ms\n");
  log_line(line);
}

bool Fb::program_pipeline() const {
  if (!have_pending_) {
    return false;
  }
  /* Next step, for pending_.port:
   *   1. Pixel clock for pending_.refresh_millihz (mailbox, or the PHY).
   *   2. HVS display list at BCM2712_HVS_PHYS whose plane is this surface.
   *   3. Pixel valve kPorts[port].pixel_valve, timed from the mode.
   *   4. TMDS on kPorts[port].hdmi, using phy, dvp, and csc.
   * Until those writes exist, the firmware's buffer is the only scanout. */
  uint32_t port = pending_.port > 1 ? 0 : pending_.port;
  (void)kPorts[port].hdmi;
  (void)BCM2712_HVS_PHYS;
  return false;
}

void Fb::probe_pi4() {
  if (daveos_machine_is_rpi4() == 0 && !dtb_is_bcm2711()) {
    return;
  }
  flags_ |= DAVEOS_FB_FLAG_BCM2711;
  char line[160];
  size_t n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: bcm2711 HDMI0 mailbox ");
  append_hex(line, sizeof(line), &n, kBcm2711MboxPhys);
  append(line, sizeof(line), &n, "\n");
  log_line(line);
  if (!mbox_init(kBcm2711MboxPhys)) {
    log_line("hdmi: no low RAM page for the mailbox; framebuffer stays in memory\n");
    return;
  }
  uint32_t rev = 0;
  if (!mbox_revision(&rev)) {
    daveos_pmm_free(mbox_page_);
    mbox_page_ = nullptr;
    mbox_regs_ = nullptr;
    log_line("hdmi: mailbox did not answer; framebuffer stays in memory\n");
    return;
  }
  flags_ |= DAVEOS_FB_FLAG_MAILBOX;
  n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: firmware revision ");
  append_u(line, sizeof(line), &n, rev);
  append(line, sizeof(line), &n, "\n");
  log_line(line);
  uint32_t raw_disp = 0;
  bool has_ndisp = mbox_get_num_displays(&raw_disp);
  n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: firmware displays=");
  if (has_ndisp) {
    append_u(line, sizeof(line), &n, raw_disp);
  } else {
    append(line, sizeof(line), &n, "err");
  }
  append(line, sizeof(line), &n, "\n");
  log_line(line);

  const uint32_t num_disp =
      (has_ndisp && raw_disp >= 1 && raw_disp <= 8) ? raw_disp : 1;
  uint32_t best_disp = 0;
  uint32_t best_phys_w = 0, best_phys_h = 0;
  uint32_t best_edid_w = 0, best_edid_h = 0;
  bool best_has_phys = false;
  bool best_has_edid = false;
  uint64_t best_area = 0;

  for (uint32_t d = 0; d < num_disp; d++) {
    uint32_t disp_id = 0xffffffffu;
    (void)mbox_get_display_id(d, &disp_id);
    (void)mbox_set_display(d);
    uint32_t pw = 0, ph = 0;
    uint32_t ew = 0, eh = 0;
    bool hp = mbox_get_physical_wh(&pw, &ph);
    bool he = mbox_get_edid_preferred(&ew, &eh);
    n = 0;
    line[0] = '\0';
    append(line, sizeof(line), &n, "hdmi: display ");
    append_u(line, sizeof(line), &n, d);
    append(line, sizeof(line), &n, " id=");
    append_u(line, sizeof(line), &n, disp_id);
    append(line, sizeof(line), &n, " phys ");
    append_u(line, sizeof(line), &n, pw);
    append(line, sizeof(line), &n, "x");
    append_u(line, sizeof(line), &n, ph);
    append(line, sizeof(line), &n, " edid ");
    append_u(line, sizeof(line), &n, ew);
    append(line, sizeof(line), &n, "x");
    append_u(line, sizeof(line), &n, eh);
    append(line, sizeof(line), &n, "\n");
    log_line(line);

    const uint64_t area = hp ? static_cast<uint64_t>(pw) * ph : 0;
    const bool better =
        (d == 0) ||
        (he && !best_has_edid) ||
        (he == best_has_edid && area > best_area);
    if (better) {
      best_disp = d;
      best_phys_w = pw;
      best_phys_h = ph;
      best_edid_w = ew;
      best_edid_h = eh;
      best_has_phys = hp;
      best_has_edid = he;
      best_area = area;
    }
  }
  display_num_ = best_disp;
  (void)mbox_set_display(display_num_);

  /* Keep the firmware HDMI mode when the monitor lists that size. SET_PHYS
   * only resizes the framebuffer; matching EDID by changing the FB size
   * while the boot timing stays put letterboxes and blurs. If the firmware
   * size is missing from the EDID, ask for the preferred EDID mode. */
  bool got = adopt_firmware_buffer(true);
  const bool fw_usable = got && bpp_ == 32 && format_ == DAVEOS_FB_XRGB8888;
  const bool fw_listed =
      fw_usable && (!best_has_edid || mbox_edid_supports(width_, height_) ||
                    (width_ == best_edid_w && height_ == best_edid_h));
  if (!fw_listed) {
    uint32_t want_w = kPreferredWidth;
    uint32_t want_h = kPreferredHeight;
    if (best_has_edid && best_edid_w >= 640 && best_edid_h >= 480 &&
        best_edid_w <= kMaxWidth && best_edid_h <= kMaxHeight) {
      want_w = best_edid_w;
      want_h = best_edid_h;
    } else if (fw_usable && width_ >= 640 && height_ >= 480 &&
               width_ <= kMaxWidth && height_ <= kMaxHeight) {
      want_w = width_;
      want_h = height_;
    } else if (best_has_phys && best_phys_w >= 640 && best_phys_h >= 480 &&
               best_phys_w <= kMaxWidth && best_phys_h <= kMaxHeight) {
      want_w = best_phys_w;
      want_h = best_phys_h;
    }
    if (fw_usable && best_has_edid) {
      n = 0;
      line[0] = '\0';
      append(line, sizeof(line), &n, "hdmi: firmware ");
      append_u(line, sizeof(line), &n, width_);
      append(line, sizeof(line), &n, "x");
      append_u(line, sizeof(line), &n, height_);
      append(line, sizeof(line), &n, " not in EDID\n");
      log_line(line);
    }
    n = 0;
    line[0] = '\0';
    append(line, sizeof(line), &n, "hdmi: setting display ");
    append_u(line, sizeof(line), &n, display_num_);
    append(line, sizeof(line), &n, " ");
    append_u(line, sizeof(line), &n, want_w);
    append(line, sizeof(line), &n, "x");
    append_u(line, sizeof(line), &n, want_h);
    append(line, sizeof(line), &n, "\n");
    log_line(line);
    const uint64_t mode_t0 = daveos_monotonic_ns();
    (void)mailbox_set_mode(want_w, want_h);
    n = 0;
    line[0] = '\0';
    append(line, sizeof(line), &n, "hdmi: modeset ");
    append_u64(line, sizeof(line), &n,
               ns_to_ms(daveos_monotonic_ns() - mode_t0));
    append(line, sizeof(line), &n, " ms\n");
    log_line(line);
  } else if (best_has_edid &&
             (best_edid_w != width_ || best_edid_h != height_)) {
    n = 0;
    line[0] = '\0';
    append(line, sizeof(line), &n, "hdmi: keeping firmware ");
    append_u(line, sizeof(line), &n, width_);
    append(line, sizeof(line), &n, "x");
    append_u(line, sizeof(line), &n, height_);
    append(line, sizeof(line), &n, " (edid ");
    append_u(line, sizeof(line), &n, best_edid_w);
    append(line, sizeof(line), &n, "x");
    append_u(line, sizeof(line), &n, best_edid_h);
    append(line, sizeof(line), &n, ")\n");
    log_line(line);
  }
  if (best_has_edid) {
    display_width_ = best_edid_w;
    display_height_ = best_edid_h;
  }
  if (firmware_ && bpp_ == 32) {
    paint_bars();
  } else if (!firmware_) {
    log_line("hdmi: mailbox is up; scanout stays in memory until a mode is accepted\n");
  }
}

void Fb::probe_pi5() {
  if (!dtb_is_bcm2712()) {
    return;
  }
  flags_ |= DAVEOS_FB_FLAG_BCM2712;
  char line[160];
  size_t n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: bcm2712 HDMI0 ");
  append_hex(line, sizeof(line), &n, kPorts[0].hdmi);
  append(line, sizeof(line), &n, " HDMI1 ");
  append_hex(line, sizeof(line), &n, kPorts[1].hdmi);
  append(line, sizeof(line), &n, " HVS ");
  append_hex(line, sizeof(line), &n, BCM2712_HVS_PHYS);
  append(line, sizeof(line), &n, "\n");
  log_line(line);
  if (!mbox_init(BCM2712_MBOX_PHYS)) {
    log_line("hdmi: no low RAM page for the mailbox; framebuffer stays in memory\n");
    return;
  }
  log_line("hdmi: asking the firmware mailbox\n");
  uint32_t rev = 0;
  if (!mbox_revision(&rev)) {
    daveos_pmm_free(mbox_page_);
    mbox_page_ = nullptr;
    mbox_regs_ = nullptr;
    log_line("hdmi: mailbox did not answer; framebuffer stays in memory\n");
    return;
  }
  flags_ |= DAVEOS_FB_FLAG_MAILBOX;
  n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: firmware revision ");
  append_u(line, sizeof(line), &n, rev);
  append(line, sizeof(line), &n, "\n");
  log_line(line);
  if (!adopt_firmware_buffer(false)) {
    log_line("hdmi: mailbox is up; scanout stays in memory until modeset exists\n");
  }
}

long Fb::set_mode(const DaveosFbMode& mode) {
  if (mode.port > 1 || mode.width == 0 || mode.height == 0 ||
      mode.width > kMaxWidth || mode.height > kMaxHeight) {
    return -DAVEOS_EINVAL;
  }
  uint32_t format = mode.format == 0 ? format_ : mode.format;
  if (format != DAVEOS_FB_XRGB8888 && format != DAVEOS_FB_XBGR8888) {
    return -DAVEOS_EINVAL;
  }
  /* HDMI0 only. A 16-bit firmware buffer is replaced with 32-bit XRGB. */
  if ((flags_ & DAVEOS_FB_FLAG_BCM2711) != 0) {
    if (mode.port != 0 || format != DAVEOS_FB_XRGB8888) {
      return -DAVEOS_EINVAL;
    }
    if (firmware_ && mode.width == width_ && mode.height == height_ &&
        format_ == DAVEOS_FB_XRGB8888) {
      port_ = 0;
      return 0;
    }
    if (!mailbox_set_mode(mode.width, mode.height)) {
      return -DAVEOS_ENOTSUP;
    }
    return 0;
  }
  if (bpp_ != 32) {
    return -DAVEOS_ENOTSUP;
  }
  pending_.width = mode.width;
  pending_.height = mode.height;
  pending_.refresh_millihz = mode.refresh_millihz;
  pending_.format = format;
  pending_.port = mode.port;
  have_pending_ = true;
  if (firmware_) {
    if (mode.width == width_ && mode.height == height_ && format == format_) {
      port_ = mode.port;
      return 0;
    }
    if (ramfb_ != nullptr) {
      /* ramfb is XRGB8888 only. A new size gets a new scanout. */
      if (format != DAVEOS_FB_XRGB8888) {
        return -DAVEOS_ENOTSUP;
      }
      if (!ramfb_modeset(mode.width, mode.height)) {
        return -DAVEOS_ENOMEM;
      }
      port_ = mode.port;
      return 0;
    }
    /* The firmware buffer is already on screen. A different geometry has
     * to go through the HVS and the HDMI block. */
    if (!program_pipeline()) {
      return -DAVEOS_ENOTSUP;
    }
    return 0;
  }
  uint32_t stride = 0;
  size_t bytes = frame_bytes(mode.width, mode.height, &stride);
  if (!grow(bytes)) {
    return -DAVEOS_ENOMEM;
  }
  width_ = mode.width;
  height_ = mode.height;
  stride_ = stride;
  format_ = format;
  port_ = mode.port;
  size_ = bytes;
  return 0;
}

long Fb::fill(const DaveosFbFill& rect) {
  if (bpp_ != 32) {
    return -DAVEOS_ENOTSUP;
  }
  if (rect.width <= 0 || rect.height <= 0) {
    return 0;
  }
  int32_t x0 = rect.x < 0 ? 0 : rect.x;
  int32_t y0 = rect.y < 0 ? 0 : rect.y;
  int32_t x1 = rect.x + rect.width;
  int32_t y1 = rect.y + rect.height;
  if (x1 > static_cast<int32_t>(width_)) {
    x1 = static_cast<int32_t>(width_);
  }
  if (y1 > static_cast<int32_t>(height_)) {
    y1 = static_cast<int32_t>(height_);
  }
  if (x0 >= x1 || y0 >= y1) {
    return 0;
  }
  uint8_t pix[4] = {
      static_cast<uint8_t>(rect.color),
      static_cast<uint8_t>(rect.color >> 8),
      static_cast<uint8_t>(rect.color >> 16),
      static_cast<uint8_t>(rect.color >> 24),
  };
  for (int32_t y = y0; y < y1; y++) {
    for (int32_t x = x0; x < x1; x++) {
      size_t pos = static_cast<size_t>(y) * stride_ +
                   static_cast<size_t>(x) * 4u;
      xfer(pos, pix, 4, true);
    }
  }
  return 0;
}

long Fb::blit(const DaveosFbBlit& req) {
  if (bpp_ != 32) {
    return -DAVEOS_ENOTSUP;
  }
  if (req.width <= 0 || req.height <= 0) {
    return 0;
  }
  if (req.src == 0 || req.src_stride == 0) {
    return -DAVEOS_EINVAL;
  }
  int32_t sx = 0;
  int32_t sy = 0;
  int32_t dx = req.x;
  int32_t dy = req.y;
  int32_t w = req.width;
  int32_t h = req.height;
  if (dx < 0) {
    sx = -dx;
    w += dx;
    dx = 0;
  }
  if (dy < 0) {
    sy = -dy;
    h += dy;
    dy = 0;
  }
  if (dx >= static_cast<int32_t>(width_) ||
      dy >= static_cast<int32_t>(height_)) {
    return 0;
  }
  if (dx + w > static_cast<int32_t>(width_)) {
    w = static_cast<int32_t>(width_) - dx;
  }
  if (dy + h > static_cast<int32_t>(height_)) {
    h = static_cast<int32_t>(height_) - dy;
  }
  if (w <= 0 || h <= 0) {
    return 0;
  }
  const size_t row_bytes = static_cast<size_t>(w) * 4u;
  if (static_cast<size_t>(sx) * 4u + row_bytes > req.src_stride) {
    return -DAVEOS_EINVAL;
  }
  if (base_ != nullptr) {
    /* Fast path: direct copy from userspace into the contiguous scanout. */
    if (dx == 0 && sx == 0 && static_cast<uint32_t>(w) == width_ &&
        req.src_stride == stride_) {
      size_t total = static_cast<size_t>(h) * stride_;
      uint8_t* dst = base_ + static_cast<size_t>(dy) * stride_;
      uintptr_t src = static_cast<uintptr_t>(req.src) +
                      static_cast<size_t>(sy) * req.src_stride;
      if (daveos_copyin(dst, src, total) != 0) {
        return -DAVEOS_EFAULT;
      }
      if (firmware_) {
        dcache(reinterpret_cast<uintptr_t>(dst), total, true);
      }
      return 0;
    }
    for (int32_t row = 0; row < h; row++) {
      uint8_t* dst = base_ + static_cast<size_t>(dy + row) * stride_ +
                     static_cast<size_t>(dx) * 4u;
      uintptr_t src = static_cast<uintptr_t>(req.src) +
                      static_cast<size_t>(sy + row) * req.src_stride +
                      static_cast<size_t>(sx) * 4u;
      if (daveos_copyin(dst, src, row_bytes) != 0) {
        return -DAVEOS_EFAULT;
      }
      if (firmware_) {
        daveos_dcache_clean_lines(reinterpret_cast<uintptr_t>(dst), row_bytes);
      }
    }
    if (firmware_) {
      daveos_memory_barrier();
    }
    return 0;
  }
  uint8_t tmp[1024];
  for (int32_t row = 0; row < h; row++) {
    size_t dst_pos = static_cast<size_t>(dy + row) * stride_ +
                     static_cast<size_t>(dx) * 4u;
    uintptr_t src_row = static_cast<uintptr_t>(req.src) +
                        static_cast<size_t>(sy + row) * req.src_stride +
                        static_cast<size_t>(sx) * 4u;
    size_t done = 0;
    while (done < row_bytes) {
      size_t n = row_bytes - done;
      if (n > sizeof(tmp)) {
        n = sizeof(tmp);
      }
      if (daveos_copyin(tmp, src_row + done, n) != 0) {
        return -DAVEOS_EFAULT;
      }
      xfer(dst_pos + done, tmp, n, true);
      done += n;
    }
  }
  return 0;
}

long Fb::read(void* buf, unsigned long len, unsigned long long pos) {
  if (buf == nullptr) {
    return -DAVEOS_EFAULT;
  }
  if (pos >= size_ || len == 0) {
    return 0;
  }
  size_t n = len;
  size_t room = size_ - static_cast<size_t>(pos);
  if (n > room) {
    n = room;
  }
  xfer(static_cast<size_t>(pos), static_cast<uint8_t*>(buf), n, false);
  return static_cast<long>(n);
}

long Fb::write(const void* buf, unsigned long len, unsigned long long pos) {
  if (buf == nullptr) {
    return -DAVEOS_EFAULT;
  }
  if (pos >= size_ || len == 0) {
    return 0;
  }
  size_t n = len;
  size_t room = size_ - static_cast<size_t>(pos);
  if (n > room) {
    n = room;
  }
  xfer(static_cast<size_t>(pos),
       const_cast<uint8_t*>(static_cast<const uint8_t*>(buf)), n, true);
  return static_cast<long>(n);
}

long Fb::ioctl(unsigned long req, unsigned long long arg) {
  if (req == DAVEOS_FBIOGET_INFO) {
    DaveosFbInfo info{};
    info.width = width_;
    info.height = height_;
    info.stride = stride_;
    info.bpp = bpp_;
    info.format = format_;
    info.size = static_cast<uint32_t>(size_);
    info.port = port_;
    info.flags = flags_;
    info.display_width = display_width_;
    info.display_height = display_height_;
    if (daveos_copyout(static_cast<uintptr_t>(arg), &info, sizeof(info)) != 0) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (req == DAVEOS_FBIOSET_MODE) {
    DaveosFbMode mode{};
    if (daveos_copyin(&mode, static_cast<uintptr_t>(arg), sizeof(mode)) != 0) {
      return -DAVEOS_EFAULT;
    }
    return set_mode(mode);
  }
  if (req == DAVEOS_FBIOFILL) {
    DaveosFbFill rect{};
    if (daveos_copyin(&rect, static_cast<uintptr_t>(arg), sizeof(rect)) != 0) {
      return -DAVEOS_EFAULT;
    }
    return fill(rect);
  }
  if (req == DAVEOS_FBIOBLIT) {
    DaveosFbBlit b{};
    if (daveos_copyin(&b, static_cast<uintptr_t>(arg), sizeof(b)) != 0) {
      return -DAVEOS_EFAULT;
    }
    return blit(b);
  }
  return -DAVEOS_ENOTSUP;
}

void Fb::log_geometry() const {
  char line[160];
  size_t n = 0;
  line[0] = '\0';
  append(line, sizeof(line), &n, "hdmi: /dev/fb0 ");
  append_u(line, sizeof(line), &n, width_);
  append(line, sizeof(line), &n, "x");
  append_u(line, sizeof(line), &n, height_);
  append(line, sizeof(line), &n, " stride ");
  append_u(line, sizeof(line), &n, stride_);
  if (ramfb_ != nullptr) {
    append(line, sizeof(line), &n, " ramfb scanout\n");
  } else {
    append(line, sizeof(line), &n, firmware_ ? " scanout\n" : " memory\n");
  }
  log_line(line);
}

int Fb::init() {
  width_ = kDefaultWidth;
  height_ = kDefaultHeight;
  bpp_ = 32;
  format_ = DAVEOS_FB_XRGB8888;
  port_ = 0;
  flags_ = 0;
  uint32_t stride = 0;
  size_t bytes = frame_bytes(width_, height_, &stride);
  stride_ = stride;
  if (!grow(bytes)) {
    return -1;
  }
  size_ = bytes;
  if (!self_check()) {
    shutdown();
    return -1;
  }
  probe_pi5();
  if ((flags_ & DAVEOS_FB_FLAG_BCM2712) == 0) {
    probe_pi4();
  }
  /* Off the Pi, the QEMU window is the scanout when fw_cfg offers ramfb.
   * The fw_cfg window does not exist on a Pi, so never probe it there. */
  if ((flags_ & (DAVEOS_FB_FLAG_BCM2712 | DAVEOS_FB_FLAG_BCM2711)) == 0 &&
      !firmware_ && probe_ramfb()) {
    if (ramfb_modeset(kDefaultWidth, kDefaultHeight)) {
      paint_bars();
    } else {
      log_line("hdmi: ramfb would not take a scanout; framebuffer stays in memory\n");
    }
  }
  return 0;
}

void Fb::shutdown() {
  free_pages();
  release_ramfb();
  release_fw_cfg();
  if (mbox_page_ != nullptr) {
    daveos_pmm_free(mbox_page_);
    mbox_page_ = nullptr;
  }
  mbox_regs_ = nullptr;
  base_ = nullptr;
  firmware_ = false;
  size_ = 0;
  capacity_ = 0;
}

Fb g_fb;
bool g_hdmi_live = false;

unsigned long long fb_size(void* ctx) {
  return static_cast<Fb*>(ctx)->size();
}

long fb_read(void* ctx, void* buf, unsigned long len, unsigned long long pos) {
  return static_cast<Fb*>(ctx)->read(buf, len, pos);
}

long fb_write(void* ctx, const void* buf, unsigned long len,
              unsigned long long pos) {
  return static_cast<Fb*>(ctx)->write(buf, len, pos);
}

long fb_ioctl(void* ctx, unsigned long req, unsigned long long arg) {
  return static_cast<Fb*>(ctx)->ioctl(req, arg);
}

const char kDevName[] = "fb0";

extern "C" {

const char daveos_mod_name[] = "hdmi";

int daveos_mod_init() {
  const uint64_t start_ns = daveos_monotonic_ns();
  /* QEMU serial boots leave the module unloaded unless daveos.hdmi= is
   * set. Returning success keeps the oneshot insmod from breaking hdmi. */
  if (daveos_machine_is_rpi4() == 0) {
    const char* cmd = daveos_cmdline();
    if (!cmdline_has(cmd, "daveos.hdmi=")) {
      daveos_kmod_log("hdmi: daveos.hdmi= not set; skip\n");
      log_hdmi_start(start_ns, daveos_monotonic_ns());
      return 0;
    }
  }
  if (g_fb.init() != 0) {
    log_hdmi_start(start_ns, daveos_monotonic_ns());
    return -1;
  }
  const uint64_t fb_ns = daveos_monotonic_ns();
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &g_fb;
  ops.size = fb_size;
  ops.read = fb_read;
  ops.write = fb_write;
  ops.ioctl = fb_ioctl;
  if (daveos_chr_add(DAVEOS_FB_RDEV(0), kDevName, &ops) != 0) {
    g_fb.shutdown();
    log_hdmi_start(start_ns, fb_ns);
    return -1;
  }
  g_hdmi_live = true;
  int mk = daveos_mknod_chr("/dev/fb0", DAVEOS_FB_RDEV(0), 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_kmod_log("hdmi: /dev/fb0 was not created; mknod c 29 0\n");
  }
  g_fb.log_geometry();
  if (daveos_machine_is_rpi4() != 0) {
    uint32_t pixel_hz = 0;
    uint32_t pixel_meas = 0;
    uint32_t bvb_hz = 0;
    uint32_t bvb_meas = 0;
    uint32_t timing_khz = 0;
    uint32_t timing_h = 0;
    uint32_t timing_v = 0;
    uint32_t timing_ht = 0;
    uint32_t timing_vt = 0;
    uint32_t timing_hz = 0;
    uint32_t timing_flags = 0;
    (void)g_fb.mbox_get_clock(kTagGetClockRate, kClockPixel, &pixel_hz);
    (void)g_fb.mbox_get_clock(kTagGetClockMeasured, kClockPixel, &pixel_meas);
    (void)g_fb.mbox_get_clock(kTagGetClockRate, kClockPixelBvb, &bvb_hz);
    (void)g_fb.mbox_get_clock(kTagGetClockMeasured, kClockPixelBvb, &bvb_meas);
    if (!g_fb.mbox_get_display_timing(kDisplayHdmi0, &timing_khz, &timing_h,
                                      &timing_v, &timing_ht, &timing_vt,
                                      &timing_hz, &timing_flags) &&
        !g_fb.mbox_get_display_timing(0, &timing_khz, &timing_h, &timing_v,
                                      &timing_ht, &timing_vt, &timing_hz,
                                      &timing_flags)) {
      (void)g_fb.mbox_get_display_timing(7, &timing_khz, &timing_h, &timing_v,
                                         &timing_ht, &timing_vt, &timing_hz,
                                         &timing_flags);
    }
    {
      char line[160];
      size_t n = 0;
      append(line, sizeof(line), &n, "hdmi: clocks pixel ");
      append_u(line, sizeof(line), &n, pixel_hz);
      append(line, sizeof(line), &n, "/");
      append_u(line, sizeof(line), &n, pixel_meas);
      append(line, sizeof(line), &n, " Hz bvb ");
      append_u(line, sizeof(line), &n, bvb_hz);
      append(line, sizeof(line), &n, "/");
      append_u(line, sizeof(line), &n, bvb_meas);
      append(line, sizeof(line), &n, " Hz audio ");
      append(line, sizeof(line), &n, g_fb.mbox_edid_has_audio() ? "yes" : "no");
      append(line, sizeof(line), &n, "\n");
      daveos_kmod_log(line);
      g_fb.mbox_log_edid_cea();
    }
    {
      char line[160];
      size_t n = 0;
      append(line, sizeof(line), &n, "hdmi: timing ");
      append_u(line, sizeof(line), &n, timing_h);
      append(line, sizeof(line), &n, "x");
      append_u(line, sizeof(line), &n, timing_v);
      append(line, sizeof(line), &n, " total ");
      append_u(line, sizeof(line), &n, timing_ht);
      append(line, sizeof(line), &n, "x");
      append_u(line, sizeof(line), &n, timing_vt);
      append(line, sizeof(line), &n, " ");
      append_u(line, sizeof(line), &n, timing_hz);
      append(line, sizeof(line), &n, " Hz clock ");
      append_u(line, sizeof(line), &n, timing_khz);
      append(line, sizeof(line), &n, " kHz flags ");
      append_hex(line, sizeof(line), &n, timing_flags);
      append(line, sizeof(line), &n, "\n");
      daveos_kmod_log(line);
    }
    if ((timing_flags & kTimingFlagDvi) != 0) {
      daveos_kmod_log("hdmi: firmware timing is DVI; HDMI audio needs HDMI\n");
    }
    /* Prefer the firmware mode clock. Clock 9/14 are not the HDMI0 TMDS
     * rate on this Pi 4, and a 4K scanout cannot run at 162 MHz. */
    if (timing_khz >= 25000u) {
      pixel_hz = timing_khz * 1000u;
    }
    if (daveos_hdmi_pcm_start(pixel_hz) != 0) {
      daveos_kmod_log("hdmi: HDMI audio did not start\n");
    }
  }
  log_hdmi_start(start_ns, fb_ns);
  return 0;
}

void daveos_mod_exit() {
  if (!g_hdmi_live) {
    return;
  }
  if (daveos_machine_is_rpi4() != 0) {
    daveos_hdmi_pcm_stop();
  }
  daveos_chr_remove(DAVEOS_FB_RDEV(0));
  g_fb.shutdown();
  g_hdmi_live = false;
  daveos_kmod_log("hdmi: unloaded\n");
}

}  // extern "C"

}  // namespace
