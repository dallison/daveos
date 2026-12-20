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

  /* Frames the stack saw on this interface (Packet::note). */
  void note_rx(size_t bytes) {
    rx_packets_++;
    rx_bytes_ += bytes;
  }
  void note_tx(size_t bytes) {
    tx_packets_++;
    tx_bytes_ += bytes;
  }
  [[nodiscard]] uint64_t rx_packets() const { return rx_packets_; }
  [[nodiscard]] uint64_t tx_packets() const { return tx_packets_; }
  [[nodiscard]] uint64_t rx_bytes() const { return rx_bytes_; }
  [[nodiscard]] uint64_t tx_bytes() const { return tx_bytes_; }

 private:
  uint64_t rx_packets_ = 0;
  uint64_t tx_packets_ = 0;
  uint64_t rx_bytes_ = 0;
  uint64_t tx_bytes_ = 0;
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
