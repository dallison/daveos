/* CYW43455 (BCM4345/6) WiFi — SDIO backplane, SDPCM/BCDC/BDC framing. */
#include "cyw43455.h"

#include "board.h"

#if defined(DAVEOS_BOARD_RPI4)

#include "cpu.h"
#include "ipv4.h"
#include "irqsave.h"
#include "net.h"
#include "sdio_bus.h"
#include "timer.h"
#include "vfs.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

/* ---- Backplane constants ---- */
constexpr uint32_t kChipId4345 = 0x4345;

/* SBSDIO F1 backplane window registers (byte addressed via CMD52). */
constexpr uint32_t kSbAddrLow = 0x1000a;
constexpr uint32_t kSbAddrMid = 0x1000b;
constexpr uint32_t kSbAddrHigh = 0x1000c;

/* F1 misc control. */
constexpr uint32_t kFuncIntMask = 0x1000e;

/* Backplane base addresses (CYW43455 / CR4). */
constexpr uint32_t kChipCommonBase = 0x18000000u;
constexpr uint32_t kSdioRevBase = 0x18002000u;
constexpr uint32_t kArmCr4Base = 0x18102000u;
constexpr uint32_t kSocramBase = 0x18004000u;
constexpr uint32_t kChipIdAddr = kChipCommonBase;

/* ARM CR4 wrapper for firmware reset. */
constexpr uint32_t kArmCr4Wrap = 0x18103000u;
constexpr uint32_t kResetCtrl = 0x800;
constexpr uint32_t kIoCtrl = 0x408;

/* SDIO/SB registers. */
constexpr uint32_t kSdioFuncIntStatus = 0x1000d;
constexpr uint32_t kSdioToSbMailbox = 0x10040;
constexpr uint32_t kSdioFuncReady = 0x10043;

/* BCDC and SDPCM. */
constexpr uint32_t kSdpcmHdrLen = 12;
constexpr uint32_t kBcdcHdrLen = 4;
constexpr uint8_t kSdpcmCtrl = 0;
constexpr uint8_t kSdpcmData = 2;

/* Firmware ioctl / iovar command IDs. */
constexpr uint32_t kWlcUp = 2;
constexpr uint32_t kWlcGetBssid = 23;
constexpr uint32_t kWlcSetInfra = 20;
constexpr uint32_t kWlcSetAuth = 22;
constexpr uint32_t kWlcSetWsec = 134;
constexpr uint32_t kWlcSetWpaAuth = 165;
constexpr uint32_t kWlcSetSsid = 26;
constexpr uint32_t kWlcSetWsecPmk = 268;
constexpr uint32_t kWlcGetVar = 262;
constexpr uint32_t kWlcSetVar = 263;

/* WPA2-PSK values. */
constexpr uint32_t kWsecAes = 4;
constexpr uint32_t kWpaAuthPsk = 0x80;

/* SDPCM frame scratch buffer. 2048 for data, plus headers. */
constexpr size_t kBufSize = 2048;

/* Firmware file paths. */
constexpr const char* kFwBin = "/lib/firmware/brcm/brcmfmac43455-sdio.bin";
constexpr const char* kFwNvram =
    "/lib/firmware/brcm/brcmfmac43455-sdio.raspberrypi,4-model-b.txt";
constexpr const char* kFwNvramFallback =
    "/lib/firmware/brcm/brcmfmac43455-sdio.txt";
constexpr const char* kFwClm = "/lib/firmware/brcm/brcmfmac43455-sdio.clm_blob";

constexpr uint32_t kBlockSize = 64;

/* State. */
bool chip_up;
bool fw_loaded;
bool is_associated;
uint8_t sdpcm_seq;
uint16_t sdpcm_reqid;
uint64_t next_poll_ns;

/* Transmit/receive buffer — shared for simplicity. */
uint8_t txbuf[kBufSize] __attribute__((aligned(4)));
uint8_t rxbuf[kBufSize] __attribute__((aligned(4)));

/* Backplane window tracker. */
uint32_t current_window;

/* ---- Backplane helpers ---- */
KStatus set_backplane_window(uint32_t addr) {
  addr &= ~0x7fffu; /* 32 KiB windows */
  if (addr == current_window) {
    return kok();
  }
  uint8_t lo = static_cast<uint8_t>((addr >> 8) & 0x80);
  uint8_t mid = static_cast<uint8_t>((addr >> 16) & 0xff);
  uint8_t hi = static_cast<uint8_t>((addr >> 24) & 0xff);
  if (auto st = SdioBus::cmd52_write(1, kSbAddrLow, lo); !st) {
    return st;
  }
  if (auto st = SdioBus::cmd52_write(1, kSbAddrMid, mid); !st) {
    return st;
  }
  if (auto st = SdioBus::cmd52_write(1, kSbAddrHigh, hi); !st) {
    return st;
  }
  current_window = addr;
  return kok();
}

KResult<uint32_t> bp_read32(uint32_t addr) {
  if (auto st = set_backplane_window(addr); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  uint32_t val = 0;
  uint32_t offset = addr & 0x7fffu;
  if (offset + 4 > 0x8000u) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  if (auto st = SdioBus::cmd53_read(1, offset | 0x08000u,
                                    &val, 4, false); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  return val;
}

KStatus bp_write32(uint32_t addr, uint32_t val) {
  if (auto st = set_backplane_window(addr); !st) {
    return st;
  }
  uint32_t offset = addr & 0x7fffu;
  return SdioBus::cmd53_write(1, offset | 0x08000u, &val, 4, false);
}

KStatus bp_write_block(uint32_t addr, const uint8_t* data, uint32_t len) {
  while (len > 0) {
    if (auto st = set_backplane_window(addr); !st) {
      return st;
    }
    uint32_t offset = addr & 0x7fffu;
    uint32_t chunk = 0x8000u - offset;
    if (chunk > len) {
      chunk = len;
    }
    /* Use block mode when chunk is a multiple of block size and > block size. */
    if (chunk >= kBlockSize && (chunk % kBlockSize) == 0) {
      if (auto st = SdioBus::cmd53_write(1, offset | 0x08000u,
                                         data, chunk, true); !st) {
        return st;
      }
    } else {
      /* Byte mode: up to 512 bytes. */
      uint32_t n = chunk > 512 ? 512 : chunk;
      if (auto st = SdioBus::cmd53_write(1, offset | 0x08000u,
                                         data, n, false); !st) {
        return st;
      }
      chunk = n;
    }
    addr += chunk;
    data += chunk;
    len -= chunk;
  }
  return kok();
}

/* ---- Chip ID check ---- */
bool verify_chip() {
  auto id = bp_read32(kChipIdAddr);
  if (!id) {
    printf("cyw43455: cannot read chip id\n");
    return false;
  }
  uint16_t chip = static_cast<uint16_t>(*id & 0xffff);
  uint16_t rev = static_cast<uint16_t>((*id >> 16) & 0xf);
  printf("cyw43455: chip=%04x rev=%u\n", chip, rev);
  if (chip != kChipId4345) {
    printf("cyw43455: unexpected chip id\n");
    return false;
  }
  return true;
}

/* ---- Firmware download ---- */
/* Load file from VFS. Returns size or 0 on failure. The buffer is
 * the caller's responsibility (must be large enough). */
size_t load_vfs_file(const char* path, uint8_t* buf, size_t capacity) {
  auto vn = vfs.lookup(path);
  if (!vn) {
    return 0;
  }
  size_t sz = vn->size();
  if (sz == 0 || sz > capacity) {
    return 0;
  }
  memcpy(buf, vn->data(), sz);
  return sz;
}

/* Parse nvram text: strip comments, whitespace lines; NUL-terminate pairs;
 * append the padding token. Returns the final length. */
size_t parse_nvram(uint8_t* raw, size_t len) {
  uint8_t* out = raw;
  const uint8_t* end = raw + len;
  const uint8_t* line = raw;
  while (line < end) {
    const uint8_t* eol = line;
    while (eol < end && *eol != '\n' && *eol != '\r') {
      eol++;
    }
    /* Skip comments and blank lines. */
    if (line < eol && *line != '#') {
      /* Trim trailing whitespace. */
      const uint8_t* trim = eol;
      while (trim > line && (trim[-1] == ' ' || trim[-1] == '\t')) {
        trim--;
      }
      if (trim > line) {
        size_t n = static_cast<size_t>(trim - line);
        if (out != line) {
          memmove(out, line, n);
        }
        out += n;
        *out++ = '\0';
      }
    }
    line = eol;
    while (line < end && (*line == '\n' || *line == '\r')) {
      line++;
    }
  }
  /* Pad to 4-byte boundary with NULs, then write the token. */
  while ((reinterpret_cast<uintptr_t>(out) & 3u) != 0) {
    *out++ = '\0';
  }
  size_t total = static_cast<size_t>(out - raw);
  /* Append 2-word footer: length token and padding. */
  uint32_t token_len = static_cast<uint32_t>(total / 4);
  token_len = (token_len >> 1) << 16 | static_cast<uint16_t>(~(token_len >> 1));
  if (total + 8 <= len + 256) {
    memcpy(out, &token_len, 4);
    out += 4;
    uint32_t zero = 0;
    memcpy(out, &zero, 4);
    out += 4;
    total += 8;
  }
  return total;
}

/* Reset the ARM CR4 core. */
void arm_cr4_reset(bool halt) {
  uint32_t io = halt ? 0x20u : 0u; /* CPUHALT bit */
  (void)bp_write32(kArmCr4Wrap + kResetCtrl, 0);
  (void)bp_write32(kArmCr4Wrap + kIoCtrl, io | 1u);
}

bool download_firmware() {
  /* Allocate a large temp buffer from the heap for firmware loading. */
  constexpr size_t kFwMax = 512u * 1024u;
  uint8_t* fw = new (std::nothrow) uint8_t[kFwMax];
  if (fw == nullptr) {
    printf("cyw43455: cannot allocate firmware buffer\n");
    return false;
  }

  /* Load firmware binary. */
  size_t fw_len = load_vfs_file(kFwBin, fw, kFwMax);
  if (fw_len == 0) {
    printf("cyw43455: firmware %s not found (will try without)\n", kFwBin);
    delete[] fw;
    return false;
  }
  printf("cyw43455: firmware %zu bytes\n", fw_len);

  /* Halt the ARM before loading. */
  arm_cr4_reset(true);

  /* Write firmware to RAM at 0x00000000 via backplane. */
  if (auto st = bp_write_block(0, fw, static_cast<uint32_t>(fw_len)); !st) {
    printf("cyw43455: firmware write failed\n");
    delete[] fw;
    return false;
  }

  /* Load nvram. */
  size_t nv_len = load_vfs_file(kFwNvram, fw, kFwMax);
  if (nv_len == 0) {
    nv_len = load_vfs_file(kFwNvramFallback, fw, kFwMax);
  }
  if (nv_len > 0) {
    nv_len = parse_nvram(fw, nv_len);
    printf("cyw43455: nvram %zu bytes\n", nv_len);
    /* CYW43455 CR4: nvram goes at top of RAM. SOCRAM size from chipcommon.
     * Assume 512 KiB or 768 KiB internal; write near the end. */
    uint32_t ram_size = 768u * 1024u;
    uint32_t nv_addr = ram_size - 4u - static_cast<uint32_t>(nv_len);
    nv_addr &= ~3u;
    if (auto st = bp_write_block(nv_addr, fw, static_cast<uint32_t>(nv_len));
        !st) {
      printf("cyw43455: nvram write failed\n");
      delete[] fw;
      return false;
    }
    /* Write the nvram length to the last 4 bytes. */
    uint32_t nvl = static_cast<uint32_t>(nv_len);
    (void)bp_write32(ram_size - 4, nvl);
  } else {
    printf("cyw43455: no nvram found\n");
  }

  delete[] fw;

  /* Release the ARM (un-halt). */
  arm_cr4_reset(false);
  printf("cyw43455: ARM released\n");

  /* Wait for F2 ready. */
  for (int i = 0; i < 500; i++) {
    auto val = SdioBus::cmd52_read(0, 0x03);
    if (val && (*val & (1u << 2)) != 0) {
      printf("cyw43455: F2 ready\n");
      return true;
    }
    /* Delay 2 ms. */
    const uint64_t end = timer.monotonic_ns() + 2000000ull;
    while (timer.monotonic_ns() < end) {
    }
  }
  printf("cyw43455: F2 ready timeout\n");
  return false;
}

/* ---- SDPCM / BCDC framing ---- */
void build_sdpcm(uint8_t* buf, uint16_t len, uint8_t channel, uint8_t seq) {
  memset(buf, 0, kSdpcmHdrLen);
  /* HW header: frame length (LE16) + ~length (LE16). */
  buf[0] = static_cast<uint8_t>(len);
  buf[1] = static_cast<uint8_t>(len >> 8);
  uint16_t notlen = static_cast<uint16_t>(~len);
  buf[2] = static_cast<uint8_t>(notlen);
  buf[3] = static_cast<uint8_t>(notlen >> 8);
  /* SW header. */
  buf[4] = seq;
  buf[5] = channel;
  buf[6] = 0;  /* next length */
  buf[7] = 0;
  buf[8] = static_cast<uint8_t>(kSdpcmHdrLen); /* data offset */
  buf[9] = 0;
  buf[10] = 0; /* flow control */
  buf[11] = 0; /* max seq */
}

struct BcdcHeader {
  uint8_t flags;
  uint8_t priority;
  uint16_t flags2;
};

void build_bcdc_ctrl(uint8_t* buf, uint32_t cmd, uint16_t len, uint16_t id,
                     bool set) {
  buf[0] = set ? 2u : 0u; /* flags: set */
  buf[1] = 0; /* priority / if_idx */
  buf[2] = static_cast<uint8_t>(id);
  buf[3] = static_cast<uint8_t>(id >> 8);
  /* Command at +4 (LE32). */
  buf[4] = static_cast<uint8_t>(cmd);
  buf[5] = static_cast<uint8_t>(cmd >> 8);
  buf[6] = static_cast<uint8_t>(cmd >> 16);
  buf[7] = static_cast<uint8_t>(cmd >> 24);
  /* Payload length at +8 (LE32). */
  buf[8] = static_cast<uint8_t>(len);
  buf[9] = static_cast<uint8_t>(len >> 8);
  buf[10] = 0;
  buf[11] = 0;
  /* Status at +12 (LE32) = 0. */
  buf[12] = 0;
  buf[13] = 0;
  buf[14] = 0;
  buf[15] = 0;
}

/* Send a BCDC ioctl (set/get) over SDPCM control channel.
 * |payload| is copied after the 16-byte BCDC header. */
KStatus ioctl(uint32_t cmd, bool set, const void* payload, uint16_t pay_len,
              void* resp, uint16_t resp_cap) {
  uint16_t total = kSdpcmHdrLen + 16 + pay_len;
  if (total > kBufSize) {
    return kerr(KError::Inval);
  }
  /* Round up to 64-byte alignment for SDIO. */
  uint16_t padded = static_cast<uint16_t>((total + kBlockSize - 1) &
                                          ~(kBlockSize - 1));

  uint16_t id = sdpcm_reqid++;
  memset(txbuf, 0, padded);
  build_sdpcm(txbuf, padded, kSdpcmCtrl, sdpcm_seq++);
  build_bcdc_ctrl(txbuf + kSdpcmHdrLen, cmd, pay_len, id, set);
  if (payload != nullptr && pay_len > 0) {
    memcpy(txbuf + kSdpcmHdrLen + 16, payload, pay_len);
  }

  if (auto st = SdioBus::cmd53_write(2, 0, txbuf, padded, false); !st) {
    return st;
  }

  /* Wait for a response. */
  for (int attempt = 0; attempt < 200; attempt++) {
    const uint64_t end = timer.monotonic_ns() + 2000000ull;
    while (timer.monotonic_ns() < end) {
    }

    /* Check if data is available on F2. */
    auto status = SdioBus::cmd52_read(0, kSdioFuncIntStatus);
    if (!status || (*status & (1u << 1)) == 0) {
      continue;
    }

    /* Read response frame. */
    memset(rxbuf, 0, kBufSize);
    if (auto st = SdioBus::cmd53_read(2, 0, rxbuf, kBufSize, false); !st) {
      continue;
    }

    uint16_t frame_len = static_cast<uint16_t>(rxbuf[0]) |
                         (static_cast<uint16_t>(rxbuf[1]) << 8);
    if (frame_len < kSdpcmHdrLen + 16 || frame_len > kBufSize) {
      continue;
    }

    uint8_t channel = rxbuf[5];
    if (channel != kSdpcmCtrl) {
      continue; /* Not a control response; skip for now. */
    }

    uint8_t data_off = rxbuf[8];
    if (data_off < kSdpcmHdrLen) {
      data_off = static_cast<uint8_t>(kSdpcmHdrLen);
    }
    /* BCDC response: check request id match. */
    uint16_t rid = static_cast<uint16_t>(rxbuf[data_off + 2]) |
                   (static_cast<uint16_t>(rxbuf[data_off + 3]) << 8);
    if (rid != id) {
      continue;
    }

    int32_t bcdc_status;
    memcpy(&bcdc_status, rxbuf + data_off + 12, 4);
    if (bcdc_status != 0) {
      return kerr(KError::Fault);
    }

    if (resp != nullptr && resp_cap > 0) {
      uint16_t avail = static_cast<uint16_t>(frame_len - data_off - 16);
      if (avail > resp_cap) {
        avail = resp_cap;
      }
      memcpy(resp, rxbuf + data_off + 16, avail);
    }
    return kok();
  }
  return kerr(KError::Fault);
}

/* Convenience: ioctl set with a uint32 value. */
KStatus ioctl_set_u32(uint32_t cmd, uint32_t val) {
  return ioctl(cmd, true, &val, 4, nullptr, 0);
}

/* iovar set: "varname\0" + value bytes. */
KStatus iovar_set(const char* name, const void* val, uint16_t val_len) {
  size_t nlen = strlen(name) + 1;
  uint16_t total = static_cast<uint16_t>(nlen + val_len);
  uint8_t tmp[256];
  if (total > sizeof(tmp)) {
    return kerr(KError::Inval);
  }
  memcpy(tmp, name, nlen);
  if (val != nullptr && val_len > 0) {
    memcpy(tmp + nlen, val, val_len);
  }
  return ioctl(kWlcSetVar, true, tmp, total, nullptr, 0);
}

KStatus iovar_set_u32(const char* name, uint32_t val) {
  return iovar_set(name, &val, 4);
}

void drain_rx();

/* ---- WPA2 join ---- */
KStatus do_join_wpa2(const char* ssid, const char* psk) {
  /* WLC_UP */
  if (auto st = ioctl(kWlcUp, true, nullptr, 0, nullptr, 0); !st) {
    printf("cyw43455: WLC_UP failed\n");
    return st;
  }

  /* INFRA = 1 */
  if (auto st = ioctl_set_u32(kWlcSetInfra, 1); !st) {
    printf("cyw43455: set INFRA failed\n");
    return st;
  }

  /* auth = 0 (open system) */
  if (auto st = ioctl_set_u32(kWlcSetAuth, 0); !st) {
    printf("cyw43455: set auth failed\n");
    return st;
  }

  /* wsec = 4 (AES-CCMP) */
  if (auto st = ioctl_set_u32(kWlcSetWsec, kWsecAes); !st) {
    printf("cyw43455: set wsec failed\n");
    return st;
  }

  /* wpa_auth = 0x80 (WPA2-PSK) */
  if (auto st = ioctl_set_u32(kWlcSetWpaAuth, kWpaAuthPsk); !st) {
    printf("cyw43455: set wpa_auth failed\n");
    return st;
  }

  /* sup_wpa = 1 (enable firmware supplicant) */
  if (auto st = iovar_set_u32("sup_wpa", 1); !st) {
    printf("cyw43455: set sup_wpa failed\n");
    return st;
  }

  /* WLC_SET_WSEC_PMK: passphrase with flag 0x0001. */
  struct {
    uint16_t key_len;
    uint16_t flags;
    uint8_t key[64];
  } pmk;
  memset(&pmk, 0, sizeof(pmk));
  size_t psk_len = strlen(psk);
  if (psk_len > 63) {
    psk_len = 63;
  }
  pmk.key_len = static_cast<uint16_t>(psk_len);
  pmk.flags = 1; /* passphrase (not raw PMK) */
  memcpy(pmk.key, psk, psk_len);
  if (auto st = ioctl(kWlcSetWsecPmk, true, &pmk, sizeof(pmk),
                      nullptr, 0); !st) {
    printf("cyw43455: set PMK failed\n");
    return st;
  }

  /* WLC_SET_SSID: join. */
  struct {
    uint32_t ssid_len;
    uint8_t ssid[32];
    uint32_t pad[2]; /* scan type, bssid */
  } join;
  memset(&join, 0, sizeof(join));
  size_t slen = strlen(ssid);
  if (slen > 32) {
    slen = 32;
  }
  join.ssid_len = static_cast<uint32_t>(slen);
  memcpy(join.ssid, ssid, slen);
  if (auto st = ioctl(kWlcSetSsid, true, &join, sizeof(join),
                      nullptr, 0); !st) {
    printf("cyw43455: join failed\n");
    return st;
  }

  printf("cyw43455: join requested for '%s'\n", ssid);

  /* Poll WLC_GET_BSSID until associated or ~15 s. Drain RX so join
   * events do not fill the firmware queue. */
  constexpr uint64_t kJoinBudgetNs = 15000000000ull;
  const uint64_t deadline = timer.monotonic_ns() + kJoinBudgetNs;
  uint8_t bssid[6]{};
  while (timer.monotonic_ns() < deadline) {
    drain_rx();
    memset(bssid, 0, sizeof(bssid));
    if (auto st = ioctl(kWlcGetBssid, false, nullptr, 0, bssid, 6); st) {
      bool nonzero = false;
      for (int i = 0; i < 6; ++i) {
        if (bssid[i] != 0) {
          nonzero = true;
          break;
        }
      }
      if (nonzero) {
        is_associated = true;
        printf("cyw43455: associated %02x:%02x:%02x:%02x:%02x:%02x\n",
               bssid[0], bssid[1], bssid[2], bssid[3], bssid[4],
               bssid[5]);
        return kok();
      }
    }
    const uint64_t end = timer.monotonic_ns() + 50000000ull;
    while (timer.monotonic_ns() < end) {
    }
  }
  is_associated = false;
  printf("cyw43455: association timed out\n");
  return kerr(KError::Fault);
}

/* ---- NetDevice ---- */
class WlanDevice;
WlanDevice* wlan;

class WlanDevice final : public NetDevice {
 public:
  const char* name() const override { return "wlan0"; }
  void mac(uint8_t out[6]) const override { memcpy(out, mac_, 6); }
  KStatus transmit(std::span<const uint8_t> frame) override;

  uint8_t mac_[6]{};
};

KStatus WlanDevice::transmit(std::span<const uint8_t> frame) {
  if (frame.size() < 14 || frame.size() > 1518) {
    return kerr(KError::Inval);
  }
  if (!fw_loaded) {
    return kerr(KError::Again);
  }

  IrqSave lock;
  /* BDC header: flags=0x20 (version 2), pad=2 for 4-byte alignment. */
  constexpr uint8_t kBdcHdrLen = 4;
  constexpr uint8_t kBdcPad = 2;
  uint16_t total = static_cast<uint16_t>(kSdpcmHdrLen + kBdcHdrLen +
                                         kBdcPad + frame.size());
  uint16_t padded = static_cast<uint16_t>((total + kBlockSize - 1) &
                                          ~(kBlockSize - 1));
  if (padded > kBufSize) {
    return kerr(KError::Inval);
  }
  memset(txbuf, 0, padded);
  build_sdpcm(txbuf, padded, kSdpcmData, sdpcm_seq++);
  /* BDC header after SDPCM. */
  txbuf[kSdpcmHdrLen] = 0x20; /* version 2 */
  txbuf[kSdpcmHdrLen + 1] = 0; /* priority */
  txbuf[kSdpcmHdrLen + 2] = 0; /* flags2 */
  txbuf[kSdpcmHdrLen + 3] = kBdcPad; /* data offset (2 bytes of padding) */
  memcpy(txbuf + kSdpcmHdrLen + kBdcHdrLen + kBdcPad,
         frame.data(), frame.size());

  return SdioBus::cmd53_write(2, 0, txbuf, padded, false);
}

/* ---- RX polling ---- */
void drain_rx() {
  if (!fw_loaded || wlan == nullptr) {
    return;
  }
  for (unsigned n = 0; n < 16; n++) {
    auto status = SdioBus::cmd52_read(0, kSdioFuncIntStatus);
    if (!status || (*status & (1u << 1)) == 0) {
      break;
    }
    memset(rxbuf, 0, kBufSize);
    if (auto st = SdioBus::cmd53_read(2, 0, rxbuf, kBufSize, false); !st) {
      break;
    }
    uint16_t frame_len = static_cast<uint16_t>(rxbuf[0]) |
                         (static_cast<uint16_t>(rxbuf[1]) << 8);
    if (frame_len < kSdpcmHdrLen + kBcdcHdrLen || frame_len > kBufSize) {
      continue;
    }
    uint8_t channel = rxbuf[5];
    uint8_t data_off = rxbuf[8];
    if (data_off < kSdpcmHdrLen) {
      data_off = static_cast<uint8_t>(kSdpcmHdrLen);
    }
    if (channel == kSdpcmData) {
      /* BDC data frame → Ethernet. Strip BDC header + padding. */
      uint8_t bdc_pad = rxbuf[data_off + 3] * 2;
      uint8_t eth_off = data_off + kBcdcHdrLen + bdc_pad;
      if (eth_off + 14 <= frame_len) {
        uint16_t eth_len = static_cast<uint16_t>(frame_len - eth_off);
        Ipv4::input(wlan, std::span<const uint8_t>(rxbuf + eth_off, eth_len));
      }
    }
    /* Control / event frames are consumed silently. */
  }
}

/* Read the MAC from the firmware via "cur_etheraddr" iovar. */
bool read_mac(uint8_t out[6]) {
  uint8_t buf[32]{};
  size_t nlen = strlen("cur_etheraddr") + 1;
  memset(buf, 0, sizeof(buf));
  memcpy(buf, "cur_etheraddr", nlen);
  uint8_t resp[6]{};
  if (auto st = ioctl(kWlcGetVar, false, buf, static_cast<uint16_t>(nlen),
                      resp, 6); !st) {
    return false;
  }
  memcpy(out, resp, 6);
  return true;
}

}  // namespace

namespace Cyw43455 {

int init() {
  chip_up = false;
  fw_loaded = false;
  is_associated = false;
  sdpcm_seq = 0;
  sdpcm_reqid = 1;
  current_window = ~0u;
  next_poll_ns = 0;
  wlan = nullptr;

  printf("cyw43455: init\n");

  /* Probe the SDIO bus. */
  if (SdioBus::probe() != 0) {
    printf("cyw43455: SDIO bus probe failed\n");
    return -1;
  }

  /* Enable F1 (backplane) and set block size. */
  if (auto st = SdioBus::enable_function(1); !st) {
    printf("cyw43455: enable F1 failed\n");
    return -1;
  }
  if (auto st = SdioBus::set_block_size(1, kBlockSize); !st) {
    printf("cyw43455: set F1 block size failed\n");
    return -1;
  }
  if (auto st = SdioBus::set_block_size(2, kBlockSize); !st) {
    printf("cyw43455: set F2 block size failed\n");
    return -1;
  }

  if (!verify_chip()) {
    return -1;
  }
  chip_up = true;

  /* Try firmware download. */
  fw_loaded = download_firmware();
  if (!fw_loaded) {
    printf("cyw43455: running without firmware (limited)\n");
    return 0;
  }

  /* Enable F2 (data transfer). */
  if (auto st = SdioBus::enable_function(2); !st) {
    printf("cyw43455: enable F2 failed\n");
    fw_loaded = false;
    return 0;
  }

  /* Register wlan0 NetDevice. */
  auto dev = std::unique_ptr<WlanDevice>(new (std::nothrow) WlanDevice{});
  if (!dev) {
    return -1;
  }
  if (!read_mac(dev->mac_)) {
    printf("cyw43455: cannot read MAC; using default\n");
    /* Use a locally-administered OUI. */
    dev->mac_[0] = 0xb8;
    dev->mac_[1] = 0x27;
    dev->mac_[2] = 0xeb;
    dev->mac_[3] = 0x01;
    dev->mac_[4] = 0x02;
    dev->mac_[5] = 0x03;
  }
  wlan = dev.get();
  if (!NetRegistry::add(std::move(dev))) {
    printf("cyw43455: NetRegistry add failed\n");
    wlan = nullptr;
    return -1;
  }
  printf("cyw43455: wlan0 %02x:%02x:%02x:%02x:%02x:%02x\n",
         wlan->mac_[0], wlan->mac_[1], wlan->mac_[2],
         wlan->mac_[3], wlan->mac_[4], wlan->mac_[5]);

  /* Load CLM blob if present. */
  constexpr size_t kClmMax = 64u * 1024u;
  uint8_t* clm = new (std::nothrow) uint8_t[kClmMax];
  if (clm != nullptr) {
    size_t clen = load_vfs_file(kFwClm, clm, kClmMax);
    if (clen > 0) {
      printf("cyw43455: CLM blob %zu bytes (upload not yet implemented)\n",
             clen);
    }
    delete[] clm;
  }

  /* Optional /etc/wifi.conf: ssid=... / psk=... (mode 0600 on image). */
  char conf[512]{};
  size_t conf_len = load_vfs_file("/etc/wifi.conf",
                                  reinterpret_cast<uint8_t*>(conf),
                                  sizeof(conf) - 1);
  if (conf_len > 0) {
    conf[conf_len] = '\0';
    char ssid[33]{};
    char psk[64]{};
    auto take = [](const char* key, char* out, size_t out_len,
                   const char* text) {
      const char* p = strstr(text, key);
      if (p == nullptr) {
        return false;
      }
      p += strlen(key);
      size_t i = 0;
      while (p[i] != '\0' && p[i] != '\n' && p[i] != '\r' && i + 1 < out_len) {
        out[i] = p[i];
        ++i;
      }
      out[i] = '\0';
      return i > 0;
    };
    if (take("ssid=", ssid, sizeof(ssid), conf) &&
        take("psk=", psk, sizeof(psk), conf)) {
      if (strcmp(ssid, "CHANGE_ME") == 0 || strcmp(psk, "CHANGE_ME") == 0) {
        printf("cyw43455: /etc/wifi.conf still has CHANGE_ME; skip join\n");
      } else {
        printf("cyw43455: joining '%s' from /etc/wifi.conf\n", ssid);
        if (auto st = do_join_wpa2(ssid, psk); !st) {
          printf("cyw43455: wifi.conf join failed\n");
        }
      }
    } else {
      printf("cyw43455: /etc/wifi.conf missing ssid= or psk=\n");
    }
  } else {
    printf("cyw43455: no /etc/wifi.conf; leave wlan0 unassociated\n");
  }

  printf("cyw43455: init ok\n");
  return 0;
}

KStatus join_wpa2(const char* ssid, const char* psk) {
  if (!fw_loaded || wlan == nullptr) {
    return kerr(KError::Nxio);
  }
  if (ssid == nullptr || psk == nullptr) {
    return kerr(KError::Inval);
  }
  return do_join_wpa2(ssid, psk);
}

bool associated() { return is_associated; }

void service(uint64_t now_ns) {
  if (!fw_loaded || wlan == nullptr) {
    return;
  }
  if (now_ns < next_poll_ns) {
    return;
  }
  next_poll_ns = now_ns + 10000000; /* 10 ms */
  drain_rx();
}

}  // namespace Cyw43455

#else /* !DAVEOS_BOARD_RPI4 */

namespace Cyw43455 {
int init() { return -1; }
KStatus join_wpa2(const char*, const char*) { return kerr(KError::Nxio); }
bool associated() { return false; }
void service(uint64_t) {}
}  // namespace Cyw43455

#endif /* DAVEOS_BOARD_RPI4 */
