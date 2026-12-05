/*
 * Loadable HDMI driver for the Raspberry Pi 5, with a framebuffer that
 * also works on machines that have no HDMI.
 *
 * /dev/fb0 is a byte-addressable surface (see fb_abi.h). On a BCM2712 the
 * driver asks the VideoCore property mailbox for the buffer the firmware
 * is already scanning out and, when that answers, points the device at
 * it. Pixel writes then show up on the connector the firmware lit.
 *
 * Under QEMU virt, when the run has -device ramfb, the driver finds
 * fw_cfg "etc/ramfb" and hands the device a contiguous scanout it owns.
 * That is the host window (-display cocoa). Without ramfb the surface is
 * plain memory.
 *
 * Programming the HVS, the pixel valve, and the HDMI PHY is not done yet.
 * program_pipeline() is that step: a mode the firmware buffer cannot
 * satisfy is remembered and rejected until the register sequence exists.
 * The bases it will use are in bcm2712_hdmi.h.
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
/* Match fbterm's preferred surface so the cocoa window opens large as soon
 * as hdmi.ko loads (before fbterm modesets). */
constexpr uint32_t kDefaultWidth = 2560;
constexpr uint32_t kDefaultHeight = 1920;
constexpr uint32_t kMaxWidth = 3840;
constexpr uint32_t kMaxHeight = 2160;
constexpr uint32_t kMaxPages = 2025; /* 1920x1080 XRGB, stride 7680 */
constexpr uint32_t kCacheLine = 64;
constexpr uint32_t kMboxChan = 8;
constexpr uint32_t kMboxFull = 0x80000000u;
constexpr uint32_t kMboxEmpty = 0x40000000u;
constexpr uint32_t kMboxRequest = 0;
constexpr uint32_t kMboxSuccess = 0x80000000u;
constexpr uint32_t kTagFirmware = 0x00000001u;
constexpr uint32_t kTagAllocate = 0x00040001u;
constexpr uint32_t kTagGetPhys = 0x00040003u;
constexpr uint32_t kTagGetDepth = 0x00040005u;
constexpr uint32_t kTagGetOrder = 0x00040006u;
constexpr uint32_t kTagGetPitch = 0x00040008u;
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

  int init();
  void shutdown();
  void log_geometry() const;

  [[nodiscard]] unsigned long long size() const { return size_; }
  long read(void* buf, unsigned long len, unsigned long long pos);
  long write(const void* buf, unsigned long len, unsigned long long pos);
  long ioctl(unsigned long req, unsigned long long arg);

 private:
  [[nodiscard]] uint8_t* at(size_t pos) const;
  void xfer(size_t pos, uint8_t* buf, size_t n, bool to_fb);
  void dcache(uintptr_t va, size_t n, bool clean);
  bool grow(size_t bytes);
  bool self_check();
  void probe_pi5();
  bool mbox_init();
  bool mbox_call(uint32_t* msg);
  bool mbox_revision(uint32_t* rev);
  bool adopt_firmware_buffer();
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
  uintptr_t end = va + n;
  va &= ~(static_cast<uintptr_t>(kCacheLine) - 1u);
  for (; va < end; va += kCacheLine) {
    if (clean) {
      daveos_dcache_clean(va);
    } else {
      daveos_dcache_invalidate(va);
    }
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

bool Fb::mbox_init() {
  /* The property buffer has to sit in the low 1 GiB. The VideoCore still
   * receives that buffer through the 0xC0000000 alias. Framebuffer
   * addresses inside the reply are plain ARM physical addresses. */
  void* hold[32];
  int nhold = 0;
  void* found = nullptr;
  for (int i = 0; i < 32 && found == nullptr; i++) {
    void* page = daveos_pmm_alloc();
    if (page == nullptr) {
      break;
    }
    uintptr_t pa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(page));
    if (pa < 0x40000000ull) {
      found = page;
    } else if (nhold < 32) {
      hold[nhold++] = page;
    } else {
      daveos_pmm_free(page);
    }
  }
  for (int i = 0; i < nhold; i++) {
    daveos_pmm_free(hold[i]);
  }
  if (found == nullptr) {
    return false;
  }
  mbox_page_ = found;
  mbox_regs_ = reinterpret_cast<volatile uint32_t*>(
      daveos_phys_to_virt(BCM2712_MBOX_PHYS));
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

bool Fb::adopt_firmware_buffer() {
  auto* msg = static_cast<uint32_t*>(mbox_page_);
  memset(msg, 0, kPage);
  /* One property list: physical size, depth, pixel order, pitch, then
   * allocate the firmware's scanout buffer. No SET tags, so a Pi whose
   * firmware ignores mode changes keeps the mode it already programmed. */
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
  msg[15] = kTagGetPitch;
  msg[16] = 4;
  msg[17] = 0;
  msg[19] = kTagAllocate;
  msg[20] = 8;
  msg[21] = 4; /* request length: the alignment word */
  msg[22] = kPage;
  msg[24] = 0;
  if (!mbox_call(msg)) {
    return false;
  }
  uint32_t width = msg[5];
  uint32_t height = msg[6];
  uint32_t depth = msg[10];
  uint32_t order = msg[14];
  uint32_t pitch = msg[18];
  uint32_t base = msg[22];
  uint32_t bytes = msg[23];
  display_width_ = width;
  display_height_ = height;
  if (width == 0 || height == 0 || width > 8192 || height > 8192 ||
      pitch == 0 || pitch > 65536 || bytes < pitch || base == 0 ||
      bytes > (32u * 1024u * 1024u)) {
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
  size_ = span;
  flags_ |= DAVEOS_FB_FLAG_SCANOUT;
  return true;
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

/* Eight color bars, so the window shows the module is live. Written a row
 * at a time through xfer(). */
void Fb::paint_bars() {
  static uint8_t row[kMaxWidth * 4u];
  for (uint32_t y = 0; y < height_; y++) {
    for (uint32_t x = 0; x < width_; x++) {
      uint32_t c = kBars[(x * 8u) / width_];
      row[x * 4u + 0] = static_cast<uint8_t>(c);
      row[x * 4u + 1] = static_cast<uint8_t>(c >> 8);
      row[x * 4u + 2] = static_cast<uint8_t>(c >> 16);
      row[x * 4u + 3] = 0;
    }
    xfer(static_cast<size_t>(y) * stride_, row, width_ * 4u, true);
  }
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

void Fb::probe_pi5() {
  if (!dtb_is_bcm2712()) {
    log_line("hdmi: no bcm2712 in the devicetree; framebuffer is memory only\n");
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
  if (!mbox_init()) {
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
  if (!adopt_firmware_buffer()) {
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
  /* Off the Pi, the QEMU window is the scanout when fw_cfg offers ramfb.
   * On a BCM2712 the fw_cfg window does not exist, so never probe it there. */
  if ((flags_ & DAVEOS_FB_FLAG_BCM2712) == 0 && !firmware_ && probe_ramfb()) {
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
  if (g_fb.init() != 0) {
    return -1;
  }
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &g_fb;
  ops.size = fb_size;
  ops.read = fb_read;
  ops.write = fb_write;
  ops.ioctl = fb_ioctl;
  if (daveos_chr_add(DAVEOS_FB_RDEV(0), kDevName, &ops) != 0) {
    g_fb.shutdown();
    return -1;
  }
  int mk = daveos_mknod_chr("/dev/fb0", DAVEOS_FB_RDEV(0), 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_kmod_log("hdmi: /dev/fb0 was not created; mknod c 29 0\n");
  }
  g_fb.log_geometry();
  return 0;
}

void daveos_mod_exit() {
  daveos_chr_remove(DAVEOS_FB_RDEV(0));
  g_fb.shutdown();
  daveos_kmod_log("hdmi: unloaded\n");
}

}  // extern "C"

}  // namespace
