#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

/*
 * Network interface plugin. Drivers (builtin or loadable .ko) subclass
 * NetDevice and register with NetRegistry.
 */
class NetDevice {
 public:
  virtual ~NetDevice() = default;

  [[nodiscard]] virtual const char* name() const = 0;
  virtual void mac(uint8_t out[6]) const = 0;
  [[nodiscard]] virtual KStatus transmit(std::span<const uint8_t> frame) = 0;
};

/* Software loopback: TX is delivered straight into Ipv4::input. */
class LoopbackDevice final : public NetDevice {
 public:
  [[nodiscard]] const char* name() const override { return "lo"; }
  void mac(uint8_t out[6]) const override;
  [[nodiscard]] KStatus transmit(std::span<const uint8_t> frame) override;
};

namespace NetRegistry {

[[nodiscard]] KStatus add(std::unique_ptr<NetDevice> dev);
void remove(const char* name);
[[nodiscard]] NetDevice* find(const char* name);

[[nodiscard]] size_t count();
[[nodiscard]] NetDevice* at(size_t index);

}  // namespace NetRegistry
