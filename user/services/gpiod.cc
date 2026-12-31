/*
 * GPIO driver as a process. drvd starts it with a service endpoint on
 * descriptor 3; it needs no other descriptor or privilege.
 *
 * On Pi 4 it asks the kernel for the board-authorized MMIO grant for the
 * BCM2711 GPIO controller and drives the registers directly; pins the
 * kernel has reserved (UART0 on GPIO 14/15) are refused with EBUSY. On
 * machines without that grant (QEMU) it serves the soft model instead,
 * with the same semantics as gpio.ko on either machine.
 */
#include "gpio_model.h"
#include "service.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;

/* BCM2711 GPIO register offsets (word index = offset / 4). */
constexpr uint32_t kGpfsel = 0x00;
constexpr uint32_t kGpset = 0x1c;
constexpr uint32_t kGpclr = 0x28;
constexpr uint32_t kGplev = 0x34;
constexpr uint32_t kPupPdn = 0xe4;

/* The BCM2711 controller behind the MMIO grant. Same line interface as
 * SoftGpioLines, so the shared request semantics in gpio_model.h apply. */
class Bcm2711Gpio {
 public:
  static constexpr uint32_t kLines = 58;

  void init(volatile uint32_t* mmio) { mmio_ = mmio; }

  [[nodiscard]] uint32_t lines() const { return kLines; }
  [[nodiscard]] const char* label() const { return "bcm2711"; }
  [[nodiscard]] bool hardware() const { return true; }

  void set_direction(uint32_t line, bool output) {
    uint32_t reg = line / 10u;
    uint32_t shift = (line % 10u) * 3u;
    volatile uint32_t& sel = mmio_[(kGpfsel / 4u) + reg];
    uint32_t val = sel;
    val &= ~(7u << shift);
    if (output) {
      val |= 1u << shift;
    }
    sel = val;
  }
  /* |pull|: 0 none, 1 up, 2 down. Two bits per pin in PUP_PDN_CNTRL. */
  void set_pull(uint32_t line, int pull) {
    uint32_t reg = line / 16u;
    uint32_t shift = (line % 16u) * 2u;
    volatile uint32_t& pup = mmio_[(kPupPdn / 4u) + reg];
    uint32_t val = pup;
    val &= ~(3u << shift);
    val |= (static_cast<uint32_t>(pull) & 3u) << shift;
    pup = val;
  }
  [[nodiscard]] bool is_output(uint32_t line) const {
    uint32_t reg = line / 10u;
    uint32_t shift = (line % 10u) * 3u;
    return ((mmio_[(kGpfsel / 4u) + reg] >> shift) & 7u) == 1u;
  }
  [[nodiscard]] bool read_line(uint32_t line) const {
    uint32_t reg = line / 32u;
    uint32_t bit = line % 32u;
    return (mmio_[(kGplev / 4u) + reg] & (1u << bit)) != 0;
  }
  void write_line(uint32_t line, bool high) {
    uint32_t reg = line / 32u;
    uint32_t bit = line % 32u;
    if (high) {
      mmio_[(kGpset / 4u) + reg] = 1u << bit;
    } else {
      mmio_[(kGpclr / 4u) + reg] = 1u << bit;
    }
  }

 private:
  volatile uint32_t* mmio_ = nullptr;
};

/* SoftGpioLines gains the same introspection for the shared handler. */
bool reserved_pin(uint64_t reserved, uint32_t line) {
  return line < 64u && ((reserved >> line) & 1u) != 0;
}

int endpoint_ioctl(int fd, uint32_t req, void* arg) {
  return daveos::service::fd_result(syscall(
      SYS_ioctl, fd, static_cast<long>(req), arg));
}

uint64_t pinmux_reserved_mask(int ep_fd) {
  DaveosServicePinmuxInfo info{};
  if (endpoint_ioctl(ep_fd, DAVEOS_SERVICE_IOC_PINMUX_INFO, &info) != 0) {
    return 0;
  }
  return info.reserved_mask;
}

/* The GPIO controller page, or null where the board grants no MMIO. */
volatile uint32_t* map_gpio_mmio(int ep_fd) {
  DaveosServiceMmioMap map{0, 0, 0, 0};
  if (endpoint_ioctl(ep_fd, DAVEOS_SERVICE_IOC_MMIO_MAP, &map) != 0 ||
      map.va == 0 || map.size < 0x1000) {
    return nullptr;
  }
  return reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(map.va));
}

template <class Chip>
void handle(Chip& chip, Endpoint& ep, const Request& req) {
  switch (req.body_case()) {
    case Request::kGpioGetChipInfoFieldNumber:
      ep.reply(req, 0, [&](Reply& msg) {
        auto* info = msg.mutable_gpio_chip_info();
        info->set_name("gpiochip0");
        info->set_label(chip.label());
        info->set_lines(chip.lines());
        info->set_flags(chip.hardware() ? DAVEOS_GPIO_CHIP_HARDWARE : 0);
      });
      return;
    case Request::kGpioSetConfigFieldNumber: {
      const auto& m = req.gpio_set_config();
      const DaveosGpioConfig cfg{m.offset(), m.flags()};
      /* Re-read the mask per mutation: a bus driver may have claimed pins
       * after this driver started. */
      if (reserved_pin(pinmux_reserved_mask(ep.fd()), cfg.offset)) {
        ep.reply(req, -EBUSY);
        return;
      }
      ep.reply(req, gpio_set_config(chip, cfg) ? 0 : -EINVAL);
      return;
    }
    case Request::kGpioGetValuesFieldNumber: {
      DaveosGpioValues v{req.gpio_get_values().mask(), 0};
      if (!gpio_get_values(chip, &v)) {
        ep.reply(req, -EINVAL);
        return;
      }
      ep.reply(req, 0, [&](Reply& msg) {
        auto* m = msg.mutable_gpio_values();
        m->set_mask(v.mask);
        m->set_bits(v.bits);
      });
      return;
    }
    case Request::kGpioSetValuesFieldNumber: {
      const auto& m = req.gpio_set_values();
      const DaveosGpioValues v{m.mask(), m.bits()};
      if ((v.mask & pinmux_reserved_mask(ep.fd())) != 0) {
        ep.reply(req, -EBUSY);
        return;
      }
      ep.reply(req, gpio_set_values(chip, v) ? 0 : -EINVAL);
      return;
    }
    case Request::kCancelFieldNumber:
    case Request::kReleaseFieldNumber:
      /* Requests are answered before the next is read, so there is nothing
       * to undo. Line configuration persists for the life of the driver,
       * as it does for gpio.ko across open/close. */
      return;
    default:
      ep.reply(req, -ENOTSUP);
      return;
  }
}

}  // namespace

int main() {
  static Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) {
    return 1;
  }
  const uint64_t reserved = pinmux_reserved_mask(ep.fd());
  static SoftGpioLines soft;
  static Bcm2711Gpio hw;
  if (volatile uint32_t* mmio = map_gpio_mmio(ep.fd())) {
    hw.init(mmio);
    fprintf(stderr, "gpiod: bcm2711 gpiochip0 (reserved pins %#llx)\n",
            static_cast<unsigned long long>(reserved));
    daveos::service::notify_ready();
    while (const Request* req = ep.next()) {
      handle(hw, ep, *req);
    }
  } else {
    fprintf(stderr, "gpiod: soft gpiochip0\n");
    daveos::service::notify_ready();
    while (const Request* req = ep.next()) {
      handle(soft, ep, *req);
    }
  }
  return 0;
}
