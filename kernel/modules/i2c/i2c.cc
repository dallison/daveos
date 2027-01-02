/*
 * Loadable I2C driver.
 *
 * On a BCM2711 the module drives BSC1 at 0xfe804000 and switches GPIO 2/3
 * to ALT0, which is the header bus (/dev/i2c-1). On every other machine it
 * publishes the same device with a 256-byte EEPROM at 7-bit address 0x50:
 * a write's first byte is the offset, and a later read returns from there.
 *
 * insmod /lib/modules/i2c.ko
 */
#include "daveos_syscalls.h"
#include "i2c_abi.h"
#include "kmod_api.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uintptr_t kBsc1Phys = 0xfe804000u;
constexpr uintptr_t kGpioPhys = 0xfe200000u;
constexpr uint32_t kSoftAddr = 0x50;
/* BSC1 is wired to GPIO 2 (SDA) and GPIO 3 (SCL); claim them in the
 * pinmux registry so a userspace GPIO driver leaves them alone. */
constexpr uint64_t kClaimPins = (UINT64_C(1) << 2) | (UINT64_C(1) << 3);
constexpr uint32_t kEepromSize = 256;
constexpr uint32_t kFifoDepth = 16;
constexpr uint32_t kSpins = 1000000;

constexpr uint32_t kCRead = 1u << 0;
constexpr uint32_t kCClear = 1u << 4;
constexpr uint32_t kCStart = 1u << 7;
constexpr uint32_t kCI2cEn = 1u << 15;
constexpr uint32_t kSDone = 1u << 1;
constexpr uint32_t kSTxd = 1u << 4;
constexpr uint32_t kSRxd = 1u << 5;
constexpr uint32_t kSErr = 1u << 8;
constexpr uint32_t kSClkt = 1u << 9;
/* 1500: 100 kHz when the BSC clock is 150 MHz. */
constexpr uint32_t kDiv100k = 1500;

uint32_t be32(const uint8_t* p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
         (uint32_t)p[3];
}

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

class Bus {
 public:
  int init() {
    hardware_ = dtb_is_bcm2711();
    if (hardware_) {
      bsc_ = reinterpret_cast<volatile uint32_t*>(
          daveos_phys_to_virt(kBsc1Phys));
      pinmux();
      bsc_[5] = kDiv100k; /* DIV */
      bsc_[0] = kCI2cEn;
    } else {
      memset(eeprom_, 0, sizeof(eeprom_));
      offset_ = 0;
    }
    return 0;
  }

  void shutdown() { bsc_ = nullptr; }

  [[nodiscard]] bool hardware() const { return hardware_; }

  long xfer(uint16_t addr, uint8_t* buf, uint16_t len, bool reading) {
    if (addr > 0x7f || len == 0 || len > DAVEOS_I2C_MAX_LEN || buf == nullptr) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    if (hardware_) {
      return hw_xfer(addr, buf, len, reading);
    }
    return soft_xfer(addr, buf, len, reading);
  }

 private:
  void pinmux() {
    volatile uint32_t* gpio = reinterpret_cast<volatile uint32_t*>(
        daveos_phys_to_virt(kGpioPhys));
    /* GPIO2 and GPIO3 → ALT0 (function 4) in GPFSEL0. */
    uint32_t fsel = gpio[0];
    fsel &= ~((7u << 6) | (7u << 9));
    fsel |= (4u << 6) | (4u << 9);
    gpio[0] = fsel;
    /* Pull-ups. PUP_PDN_CNTRL_REG0 covers GPIO 0-15, 2 bits each. */
    volatile uint32_t* pup =
        reinterpret_cast<volatile uint32_t*>(daveos_phys_to_virt(kGpioPhys) +
                                             0xe4);
    uint32_t pulls = pup[0];
    pulls &= ~((3u << 4) | (3u << 6));
    pulls |= (1u << 4) | (1u << 6);
    pup[0] = pulls;
  }

  long hw_xfer(uint16_t addr, uint8_t* buf, uint16_t len, bool reading) {
    bsc_[1] = kSClkt | kSErr | kSDone;
    bsc_[3] = addr;
    bsc_[2] = len;
    uint16_t filled = 0;
    if (!reading) {
      while (filled < len && filled < kFifoDepth) {
        bsc_[4] = buf[filled++];
      }
    }
    uint32_t c = kCI2cEn | kCStart | kCClear;
    if (reading) {
      c |= kCRead;
    }
    bsc_[0] = c;
    uint16_t done = 0;
    for (uint32_t spin = 0; spin < kSpins; spin++) {
      uint32_t s = bsc_[1];
      if ((s & kSErr) != 0 || (s & kSClkt) != 0) {
        bsc_[0] = kCI2cEn | kCClear;
        bsc_[1] = kSClkt | kSErr | kSDone;
        return -static_cast<long>(DAVEOS_ENXIO);
      }
      if (reading) {
        while (done < len && (bsc_[1] & kSRxd) != 0) {
          buf[done++] = static_cast<uint8_t>(bsc_[4]);
        }
      } else {
        while (filled < len && (bsc_[1] & kSTxd) != 0) {
          bsc_[4] = buf[filled++];
        }
      }
      if ((s & kSDone) != 0 && (reading ? done == len : filled == len)) {
        bsc_[1] = kSDone;
        return len;
      }
    }
    bsc_[0] = kCI2cEn | kCClear;
    return -static_cast<long>(DAVEOS_EAGAIN);
  }

  long soft_xfer(uint16_t addr, uint8_t* buf, uint16_t len, bool reading) {
    if (addr != kSoftAddr) {
      return -static_cast<long>(DAVEOS_ENXIO);
    }
    if (reading) {
      for (uint16_t i = 0; i < len; i++) {
        buf[i] = eeprom_[offset_];
        offset_ = static_cast<uint8_t>(offset_ + 1u);
      }
      return len;
    }
    offset_ = buf[0];
    for (uint16_t i = 1; i < len; i++) {
      eeprom_[offset_] = buf[i];
      offset_ = static_cast<uint8_t>(offset_ + 1u);
    }
    return len;
  }

  bool hardware_ = false;
  volatile uint32_t* bsc_ = nullptr;
  uint8_t eeprom_[kEepromSize]{};
  uint8_t offset_ = 0;
};

struct Session {
  Bus* bus;
  uint16_t addr;
  bool have_addr;
};

Bus g_bus;
const char kDevName[] = "i2c-1";

long one_msg(Bus* bus, uint16_t addr, uint16_t flags, uint64_t user_buf,
             uint16_t len) {
  if (len == 0 || len > DAVEOS_I2C_MAX_LEN) {
    return -static_cast<long>(DAVEOS_EINVAL);
  }
  uint8_t* tmp = static_cast<uint8_t*>(daveos_malloc(len));
  if (tmp == nullptr) {
    return -static_cast<long>(DAVEOS_ENOMEM);
  }
  bool reading = (flags & DAVEOS_I2C_M_RD) != 0;
  long st = 0;
  if (!reading &&
      daveos_copyin(tmp, static_cast<uintptr_t>(user_buf), len) != 0) {
    st = -static_cast<long>(DAVEOS_EFAULT);
  } else {
    st = bus->xfer(addr, tmp, len, reading);
  }
  if (st >= 0 && reading &&
      daveos_copyout(static_cast<uintptr_t>(user_buf), tmp,
                     static_cast<size_t>(st)) != 0) {
    st = -static_cast<long>(DAVEOS_EFAULT);
  }
  daveos_free(tmp);
  return st;
}

void* bus_open(void* ctx) {
  auto* s = static_cast<Session*>(daveos_malloc(sizeof(Session)));
  if (s == nullptr) {
    return nullptr;
  }
  s->bus = static_cast<Bus*>(ctx);
  s->addr = 0;
  s->have_addr = false;
  return s;
}

void bus_release(void* file) { daveos_free(file); }

long bus_read(void* file, void* buf, unsigned long len, unsigned long long) {
  auto* s = static_cast<Session*>(file);
  if (!s->have_addr || len == 0 || len > DAVEOS_I2C_MAX_LEN) {
    return -static_cast<long>(DAVEOS_EINVAL);
  }
  return s->bus->xfer(s->addr, static_cast<uint8_t*>(buf),
                      static_cast<uint16_t>(len), true);
}

long bus_write(void* file, const void* buf, unsigned long len,
               unsigned long long) {
  auto* s = static_cast<Session*>(file);
  if (!s->have_addr || len == 0 || len > DAVEOS_I2C_MAX_LEN) {
    return -static_cast<long>(DAVEOS_EINVAL);
  }
  return s->bus->xfer(s->addr, const_cast<uint8_t*>(static_cast<const uint8_t*>(buf)),
                      static_cast<uint16_t>(len), false);
}

long bus_ioctl(void* file, unsigned long req, unsigned long long arg) {
  auto* s = static_cast<Session*>(file);
  if (req == DAVEOS_I2C_SLAVE) {
    if (arg > 0x7f) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    s->addr = static_cast<uint16_t>(arg);
    s->have_addr = true;
    return 0;
  }
  if (req == DAVEOS_I2C_FUNCS) {
    uint32_t funcs = DAVEOS_I2C_FUNC_I2C;
    if (!s->bus->hardware()) {
      funcs |= DAVEOS_I2C_FUNC_EMUL;
    }
    if (daveos_copyout(static_cast<uintptr_t>(arg), &funcs, sizeof(funcs)) !=
        0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_I2C_RDWR) {
    DaveosI2cRdwr rdwr{};
    if (daveos_copyin(&rdwr, static_cast<uintptr_t>(arg), sizeof(rdwr)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    if (rdwr.nmsgs == 0 || rdwr.nmsgs > DAVEOS_I2C_MAX_MSGS) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    DaveosI2cMsg msgs[DAVEOS_I2C_MAX_MSGS];
    if (daveos_copyin(msgs, static_cast<uintptr_t>(rdwr.msgs),
                      sizeof(DaveosI2cMsg) * rdwr.nmsgs) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    for (uint32_t i = 0; i < rdwr.nmsgs; i++) {
      long st = one_msg(s->bus, msgs[i].addr, msgs[i].flags, msgs[i].buf,
                        msgs[i].len);
      if (st < 0) {
        return st;
      }
    }
    return static_cast<long>(rdwr.nmsgs);
  }
  return -static_cast<long>(DAVEOS_ENOTSUP);
}

extern "C" {

const char daveos_mod_name[] = "i2c";

int daveos_mod_init() {
  if (daveos_pinmux_claim(kClaimPins) != 0) {
    daveos_kmod_log("i2c: GPIO 2/3 already claimed\n");
    return -1;
  }
  if (g_bus.init() != 0) {
    daveos_pinmux_release(kClaimPins);
    return -1;
  }
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &g_bus;
  ops.read = bus_read;
  ops.write = bus_write;
  ops.ioctl = bus_ioctl;
  ops.open = bus_open;
  ops.release = bus_release;
  if (daveos_chr_add(DAVEOS_I2C_RDEV(1), kDevName, &ops) != 0) {
    g_bus.shutdown();
    daveos_pinmux_release(kClaimPins);
    return -1;
  }
  int mk = daveos_mknod_chr("/dev/i2c-1", DAVEOS_I2C_RDEV(1), 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_kmod_log("i2c: /dev/i2c-1 was not created; mknod c 89 1\n");
  }
  if (g_bus.hardware()) {
    daveos_kmod_log("i2c: bcm2711 /dev/i2c-1\n");
  } else {
    daveos_kmod_log("i2c: soft /dev/i2c-1\n");
  }
  return 0;
}

void daveos_mod_exit() {
  daveos_chr_remove(DAVEOS_I2C_RDEV(1));
  g_bus.shutdown();
  daveos_pinmux_release(kClaimPins);
  daveos_kmod_log("i2c: unloaded\n");
}

}  // extern "C"

}  // namespace
