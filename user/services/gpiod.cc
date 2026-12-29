/*
 * Soft GPIO driver as a process. drvd starts it with a service endpoint on
 * descriptor 3; it needs no other descriptor or privilege.
 */
#include "gpio_model.h"
#include "service.h"

#include <stdio.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;

void handle(SoftGpioLines& chip, Endpoint& ep, const Request& req) {
  switch (req.body_case()) {
    case Request::kGpioGetChipInfoFieldNumber:
      ep.reply(req, 0, [&](Reply& msg) {
        auto* info = msg.mutable_gpio_chip_info();
        info->set_name("gpiochip0");
        info->set_label("soft");
        info->set_lines(chip.lines());
        info->set_flags(0);
      });
      return;
    case Request::kGpioSetConfigFieldNumber: {
      const auto& m = req.gpio_set_config();
      const DaveosGpioConfig cfg{m.offset(), m.flags()};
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
      ep.reply(req, gpio_set_values(chip, v) ? 0 : -EINVAL);
      return;
    }
    case Request::kCancelFieldNumber:
    case Request::kReleaseFieldNumber:
      /* The chip has no per-file state, and every request is answered before
       * the next is read, so there is nothing to undo. */
      return;
    default:
      ep.reply(req, -ENOTSUP);
      return;
  }
}

}  // namespace

int main() {
  static SoftGpioLines chip;
  static Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) {
    return 1;
  }
  while (const Request* req = ep.next()) {
    handle(chip, ep, *req);
  }
  return 0;
}
