/*
 * Loadable GPIO driver.
 *
 * On a BCM2711 (Raspberry Pi 4) the module maps the GPIO controller at
 * 0xfe200000 and drives GPFSEL / GPSET / GPCLR / GPLEV / PUP_PDN. On
 * every other machine (including QEMU virt) it publishes a soft chip so
 * the same /dev/gpiochip0 ABI can be exercised without hardware.
 *
 * insmod /lib/modules/gpio.ko
 */
#include "daveos_syscalls.h"
#include "gpio_abi.h"
#include "gpio_model.h"
#include "kmod_api.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint32_t kBcmLines = 58;
constexpr uintptr_t kBcmGpioPhys = 0xfe200000u;
constexpr uint32_t kGpfsel = 0x00;
constexpr uint32_t kGpset = 0x1c;
constexpr uint32_t kGpclr = 0x28;
constexpr uint32_t kGplev = 0x34;
constexpr uint32_t kPupPdn = 0xe4;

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

void copy_name(char* dst, size_t cap, const char* src) {
  size_t i = 0;
  if (cap == 0) {
    return;
  }
  while (src[i] != '\0' && i + 1 < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

class Chip {
 public:
  int init() {
    hardware_ = dtb_is_bcm2711();
    if (hardware_) {
      mmio_ = reinterpret_cast<volatile uint32_t*>(
          daveos_phys_to_virt(kBcmGpioPhys));
      lines_ = kBcmLines;
      copy_name(name_, sizeof(name_), "gpiochip0");
      copy_name(label_, sizeof(label_), "bcm2711");
    } else {
      mmio_ = nullptr;
      soft_ = SoftGpioLines();
      lines_ = soft_.lines();
      copy_name(name_, sizeof(name_), "gpiochip0");
      copy_name(label_, sizeof(label_), "soft");
    }
    return 0;
  }

  void shutdown() { mmio_ = nullptr; }

  [[nodiscard]] uint32_t lines() const { return lines_; }
  [[nodiscard]] bool hardware() const { return hardware_; }
  [[nodiscard]] const char* name() const { return name_; }
  [[nodiscard]] const char* label() const { return label_; }

  void set_direction(uint32_t line, bool output) {
    if (hardware_) {
      uint32_t reg = line / 10u;
      uint32_t shift = (line % 10u) * 3u;
      uint32_t val = mmio_[(kGpfsel / 4u) + reg];
      val &= ~(7u << shift);
      if (output) {
        val |= 1u << shift;
      }
      mmio_[(kGpfsel / 4u) + reg] = val;
      return;
    }
    soft_.set_direction(line, output);
  }

  void set_pull(uint32_t line, int pull) {
    if (hardware_) {
      /* BCM2711: 2 bits per pin in PUP_PDN_CNTRL_REG[0..3]. */
      uint32_t reg = line / 16u;
      uint32_t shift = (line % 16u) * 2u;
      volatile uint32_t* pup = mmio_ + (kPupPdn / 4u);
      uint32_t val = pup[reg];
      val &= ~(3u << shift);
      val |= (static_cast<uint32_t>(pull) & 3u) << shift;
      pup[reg] = val;
      return;
    }
    soft_.set_pull(line, pull);
  }

  [[nodiscard]] bool is_output(uint32_t line) const {
    if (hardware_) {
      uint32_t reg = line / 10u;
      uint32_t shift = (line % 10u) * 3u;
      uint32_t val = mmio_[(kGpfsel / 4u) + reg];
      return ((val >> shift) & 7u) == 1u;
    }
    return soft_.is_output(line);
  }

  [[nodiscard]] bool read_line(uint32_t line) const {
    if (hardware_) {
      uint32_t reg = line / 32u;
      uint32_t bit = line % 32u;
      return (mmio_[(kGplev / 4u) + reg] & (1u << bit)) != 0;
    }
    return soft_.read_line(line);
  }

  void write_line(uint32_t line, bool high) {
    if (hardware_) {
      uint32_t reg = line / 32u;
      uint32_t bit = line % 32u;
      if (high) {
        mmio_[(kGpset / 4u) + reg] = 1u << bit;
      } else {
        mmio_[(kGpclr / 4u) + reg] = 1u << bit;
      }
      return;
    }
    soft_.write_line(line, high);
  }

 private:
  bool hardware_ = false;
  uint32_t lines_ = 0;
  volatile uint32_t* mmio_ = nullptr;
  SoftGpioLines soft_;
  char name_[32]{};
  char label_[32]{};
};

Chip g_chip;
const char kDevName[] = "gpiochip0";

long chip_ioctl(void* ctx, unsigned long req, unsigned long long arg) {
  auto* chip = static_cast<Chip*>(ctx);
  if (req == DAVEOS_GPIO_GET_CHIPINFO) {
    DaveosGpioChipInfo info{};
    copy_name(info.name, sizeof(info.name), chip->name());
    copy_name(info.label, sizeof(info.label), chip->label());
    info.lines = chip->lines();
    info.flags = chip->hardware() ? DAVEOS_GPIO_CHIP_HARDWARE : 0;
    if (daveos_copyout(static_cast<uintptr_t>(arg), &info, sizeof(info)) !=
        0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_GPIO_SET_CONFIG) {
    DaveosGpioConfig cfg{};
    if (daveos_copyin(&cfg, static_cast<uintptr_t>(arg), sizeof(cfg)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return gpio_set_config(*chip, cfg) ? 0 : -static_cast<long>(DAVEOS_EINVAL);
  }
  if (req == DAVEOS_GPIO_GET_VALUES) {
    DaveosGpioValues v{};
    if (daveos_copyin(&v, static_cast<uintptr_t>(arg), sizeof(v)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    if (!gpio_get_values(*chip, &v)) {
      return -static_cast<long>(DAVEOS_EINVAL);
    }
    if (daveos_copyout(static_cast<uintptr_t>(arg), &v, sizeof(v)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return 0;
  }
  if (req == DAVEOS_GPIO_SET_VALUES) {
    DaveosGpioValues v{};
    if (daveos_copyin(&v, static_cast<uintptr_t>(arg), sizeof(v)) != 0) {
      return -static_cast<long>(DAVEOS_EFAULT);
    }
    return gpio_set_values(*chip, v) ? 0 : -static_cast<long>(DAVEOS_EINVAL);
  }
  return -static_cast<long>(DAVEOS_ENOTSUP);
}

extern "C" {

const char daveos_mod_name[] = "gpio";

int daveos_mod_init() {
  if (g_chip.init() != 0) {
    return -1;
  }
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &g_chip;
  ops.ioctl = chip_ioctl;
  if (daveos_chr_add(DAVEOS_GPIO_RDEV(0), kDevName, &ops) != 0) {
    g_chip.shutdown();
    return -1;
  }
  int mk = daveos_mknod_chr("/dev/gpiochip0", DAVEOS_GPIO_RDEV(0), 0666);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_kmod_log("gpio: /dev/gpiochip0 was not created; mknod c 254 0\n");
  }
  if (g_chip.hardware()) {
    daveos_kmod_log("gpio: bcm2711 /dev/gpiochip0\n");
  } else {
    daveos_kmod_log("gpio: soft /dev/gpiochip0\n");
  }
  return 0;
}

void daveos_mod_exit() {
  daveos_chr_remove(DAVEOS_GPIO_RDEV(0));
  g_chip.shutdown();
  daveos_kmod_log("gpio: unloaded\n");
}

}  // extern "C"

}  // namespace
