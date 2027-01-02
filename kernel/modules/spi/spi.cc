/*
 * Loadable SPI driver.
 *
 * On a BCM2711 the module drives SPI0 at 0xfe204000 and switches GPIO 7-11
 * to ALT0 (/dev/spidev0.0, chip select 0). On every other machine the same
 * device is a full-duplex loopback: received bytes are the bytes clocked
 * out, or zeros when the transmit pointer is null.
 *
 * insmod /lib/modules/spi.ko
 */
#include "daveos_syscalls.h"
#include "kmod_api.h"
#include "spi_abi.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uintptr_t kSpi0Phys = 0xfe204000u;
constexpr uintptr_t kGpioPhys = 0xfe200000u;
constexpr uint32_t kSpins = 1000000;
constexpr uint32_t kCoreHz = 250000000u;
constexpr uint32_t kDefaultHz = 100000u;
/* SPI0 is wired to GPIO 7 (CE1), 8 (CE0), 9 (MISO), 10 (MOSI), 11 (SCLK);
 * claim them in the pinmux registry so a userspace GPIO driver leaves
 * them alone. */
constexpr uint64_t kClaimPins = UINT64_C(0x1f) << 7;

constexpr uint32_t kCsRxd = 1u << 17;
constexpr uint32_t kCsTxd = 1u << 18;
constexpr uint32_t kCsDone = 1u << 16;
constexpr uint32_t kCsTa = 1u << 7;
constexpr uint32_t kCsClearRx = 1u << 5;
constexpr uint32_t kCsClearTx = 1u << 4;
constexpr uint32_t kCsCpol = 1u << 3;
constexpr uint32_t kCsCpha = 1u << 2;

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

uint32_t clock_div(uint32_t hz) {
  if (hz == 0 || hz > kCoreHz / 2u) {
    hz = kDefaultHz;
  }
  uint32_t div = kCoreHz / hz;
  if (div < 2) {
    div = 2;
  }
  if ((div & 1u) != 0) {
    div++;
  }
  if (div > 65536u) {
    div = 65536u;
  }
  return div;
}

class Bus {
 public:
  int init() {
    hardware_ = dtb_is_bcm2711();
    if (hardware_) {
      spi_ = reinterpret_cast<volatile uint32_t*>(
          daveos_phys_to_virt(kSpi0Phys));
      pinmux();
      spi_[2] = clock_div(kDefaultHz);
      spi_[0] = kCsClearRx | kCsClearTx;
    }
    return 0;
  }

  void shutdown() { spi_ = nullptr; }

  [[nodiscard]] bool hardware() const { return hardware_; }

  long xfer(uint8_t mode, uint32_t speed_hz, const uint8_t* tx, uint8_t* rx,
            uint32_t len) {
    if (len == 0 || len > DAVEOS_SPI_MAX_LEN) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    if (hardware_) {
      return hw_xfer(mode, speed_hz, tx, rx, len);
    }
    for (uint32_t i = 0; i < len; i++) {
      if (rx != nullptr) {
        rx[i] = tx != nullptr ? tx[i] : 0;
      }
    }
    return static_cast<long>(len);
  }

 private:
  void pinmux() {
    volatile uint32_t* gpio = reinterpret_cast<volatile uint32_t*>(
        daveos_phys_to_virt(kGpioPhys));
    /* GPIO7-9 ALT0 in GPFSEL0; GPIO10-11 ALT0 in GPFSEL1. */
    uint32_t fsel0 = gpio[0];
    fsel0 &= ~((7u << 21) | (7u << 24) | (7u << 27));
    fsel0 |= (4u << 21) | (4u << 24) | (4u << 27);
    gpio[0] = fsel0;
    uint32_t fsel1 = gpio[1];
    fsel1 &= ~((7u << 0) | (7u << 3));
    fsel1 |= (4u << 0) | (4u << 3);
    gpio[1] = fsel1;
    /* Pull MISO (GPIO9) up so an idle line reads 1. 2 bits per pin. */
    uint32_t pup = gpio[0xe4u / 4u];
    pup &= ~(3u << 18);
    pup |= 1u << 18;
    gpio[0xe4u / 4u] = pup;
  }

  long hw_xfer(uint8_t mode, uint32_t speed_hz, const uint8_t* tx, uint8_t* rx,
               uint32_t len) {
    uint32_t cs = kCsClearRx | kCsClearTx;
    if ((mode & DAVEOS_SPI_CPOL) != 0) {
      cs |= kCsCpol;
    }
    if ((mode & DAVEOS_SPI_CPHA) != 0) {
      cs |= kCsCpha;
    }
    /* A divisor of 65536 is stored as 0. */
    spi_[2] = clock_div(speed_hz) & 0xffffu;
    spi_[0] = cs;
    uint32_t sent = 0;
    while (sent < len && sent < 16u) {
      spi_[1] = tx != nullptr ? tx[sent] : 0;
      sent++;
    }
    spi_[0] = (cs & ~(kCsClearRx | kCsClearTx)) | kCsTa;
    uint32_t got = 0;
    for (uint32_t spin = 0; spin < kSpins && got < len; spin++) {
      uint32_t s = spi_[0];
      while (sent < len && (s & kCsTxd) != 0) {
        spi_[1] = tx != nullptr ? tx[sent] : 0;
        sent++;
        s = spi_[0];
      }
      while (got < len && (s & kCsRxd) != 0) {
        uint8_t b = static_cast<uint8_t>(spi_[1]);
        if (rx != nullptr) {
          rx[got] = b;
        }
        got++;
        s = spi_[0];
      }
      if (got == len && (s & kCsDone) != 0) {
        spi_[0] = cs & ~(kCsTa | kCsClearRx | kCsClearTx);
        return static_cast<long>(len);
      }
    }
    spi_[0] = kCsClearRx | kCsClearTx;
    return -static_cast<long>(DAVEOS_EAGAIN);
  }

  bool hardware_ = false;
  volatile uint32_t* spi_ = nullptr;
};

struct Session {
  Bus* bus;
  uint8_t mode;
  uint8_t bits;
  uint32_t speed_hz;
};

Bus g_bus;
const char kDevName[] = "spidev0.0";

long one_xfer(Session* s, const DaveosSpiTransfer& msg) {
  if (msg.len == 0 || msg.len > DAVEOS_SPI_MAX_LEN) {
    return -static_cast<long>(DAVEOS_EINVAL);
  }
  if (msg.bits_per_word != 0 && msg.bits_per_word != 8) {
    return -static_cast<long>(DAVEOS_EINVAL);
  }
  uint8_t* tx = nullptr;
  uint8_t* rx = static_cast<uint8_t*>(daveos_malloc(msg.len));
  if (rx == nullptr) {
    return -static_cast<long>(DAVEOS_ENOMEM);
  }
  long st = 0;
  if (msg.tx_buf != 0) {
    tx = static_cast<uint8_t*>(daveos_malloc(msg.len));
    if (tx == nullptr) {
      st = -static_cast<long>(DAVEOS_ENOMEM);
    } else if (daveos_copyin(tx, static_cast<uintptr_t>(msg.tx_buf),
                             msg.len) != 0) {
      st = -static_cast<long>(DAVEOS_EFAULT);
    }
  }
  if (st == 0) {
    uint32_t hz = msg.speed_hz != 0 ? msg.speed_hz : s->speed_hz;
    st = s->bus->xfer(s->mode, hz, tx, msg.rx_buf != 0 ? rx : nullptr, msg.len);
  }
  if (st >= 0 && msg.rx_buf != 0 &&
      daveos_copyout(static_cast<uintptr_t>(msg.rx_buf), rx,
                     static_cast<size_t>(st)) != 0) {
    st = -static_cast<long>(DAVEOS_EFAULT);
  }
  daveos_free(tx);
  daveos_free(rx);
  return st;
}

void* bus_open(void* ctx) {
  auto* s = static_cast<Session*>(daveos_malloc(sizeof(Session)));
  if (s == nullptr) {
    return nullptr;
  }
  s->bus = static_cast<Bus*>(ctx);
  s->mode = 0;
  s->bits = 8;
  s->speed_hz = kDefaultHz;
  return s;
}

void bus_release(void* file) { daveos_free(file); }

long bus_ioctl(void* file, unsigned long req, unsigned long long arg) {
  auto* s = static_cast<Session*>(file);
  uintptr_t u = static_cast<uintptr_t>(arg);
  if (req == DAVEOS_SPI_IOC_WR_MODE) {
    uint8_t mode = 0;
    if (daveos_copyin(&mode, u, 1) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    if ((mode & ~(DAVEOS_SPI_CPHA | DAVEOS_SPI_CPOL)) != 0) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    s->mode = mode;
    return 0;
  }
  if (req == DAVEOS_SPI_IOC_RD_MODE) {
    if (daveos_copyout(u, &s->mode, 1) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_SPI_IOC_WR_BITS) {
    uint8_t bits = 0;
    if (daveos_copyin(&bits, u, 1) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    if (bits != 8) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    s->bits = bits;
    return 0;
  }
  if (req == DAVEOS_SPI_IOC_RD_BITS) {
    if (daveos_copyout(u, &s->bits, 1) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_SPI_IOC_WR_SPEED) {
    uint32_t hz = 0;
    if (daveos_copyin(&hz, u, sizeof(hz)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    if (hz == 0) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    s->speed_hz = hz;
    return 0;
  }
  if (req == DAVEOS_SPI_IOC_RD_SPEED) {
    if (daveos_copyout(u, &s->speed_hz, sizeof(s->speed_hz)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_SPI_GET_INFO) {
    DaveosSpiInfo info{};
    info.flags = s->bus->hardware() ? DAVEOS_SPI_FLAG_HARDWARE : 0;
    info.bus = 0;
    info.cs = 0;
    if (daveos_copyout(u, &info, sizeof(info)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if ((req & 0xffu) == 0 && ((req >> 8) & 0xffu) == 0x6bu &&
      (req >> 30) == 1u) {
    uint32_t size = (req >> 16) & 0x3fffu;
    if (size == 0 || (size % sizeof(DaveosSpiTransfer)) != 0) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    uint32_t nmsgs = size / sizeof(DaveosSpiTransfer);
    if (nmsgs > DAVEOS_SPI_MAX_MSGS) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    DaveosSpiTransfer msgs[DAVEOS_SPI_MAX_MSGS];
    if (daveos_copyin(msgs, u, size) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    for (uint32_t i = 0; i < nmsgs; i++) {
      long st = one_xfer(s, msgs[i]);
      if (st < 0) {
        return st;
      }
    }
    return static_cast<long>(nmsgs);
  }
  return -static_cast<long>(DAVEOS_ENOTSUP);
}

extern "C" {

const char daveos_mod_name[] = "spi";

int daveos_mod_init() {
  if (daveos_pinmux_claim(kClaimPins) != 0) {
    daveos_kmod_log("spi: GPIO 7-11 already claimed\n");
    return -1;
  }
  if (g_bus.init() != 0) {
    daveos_pinmux_release(kClaimPins);
    return -1;
  }
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &g_bus;
  ops.ioctl = bus_ioctl;
  ops.open = bus_open;
  ops.release = bus_release;
  if (daveos_chr_add(DAVEOS_SPI_RDEV(0), kDevName, &ops) != 0) {
    g_bus.shutdown();
    daveos_pinmux_release(kClaimPins);
    return -1;
  }
  int mk = daveos_mknod_chr("/dev/spidev0.0", DAVEOS_SPI_RDEV(0), 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_kmod_log("spi: /dev/spidev0.0 was not created; mknod c 153 0\n");
  }
  if (g_bus.hardware()) {
    daveos_kmod_log("spi: bcm2711 /dev/spidev0.0\n");
  } else {
    daveos_kmod_log("spi: soft /dev/spidev0.0\n");
  }
  return 0;
}

void daveos_mod_exit() {
  daveos_chr_remove(DAVEOS_SPI_RDEV(0));
  g_bus.shutdown();
  daveos_pinmux_release(kClaimPins);
  daveos_kmod_log("spi: unloaded\n");
}

}  // extern "C"

}  // namespace
