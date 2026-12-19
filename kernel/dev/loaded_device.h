#pragma once

#include "device.h"
#include "kresult.h"

#include <cstdint>
#include <memory>

/*
 * Character-device plugin base. A registry entry is a prototype LoadedDevice;
 * open(flags) clones an open-file instance. Drivers override Device I/O and
 * open().
 */
class LoadedDevice : public Device {
 public:
  LoadedDevice(uint32_t rdev, const char* name, int flags = 0);
  ~LoadedDevice() override = default;

  [[nodiscard]] uint32_t rdev() const { return rdev_; }
  [[nodiscard]] const char* name() const { return name_; }
  [[nodiscard]] int open_flags() const { return flags_; }

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] KStatus fill_status(struct DaveWireStatus* out) const override;

  /* Prototype → open-file instance (new object; does not mutate *this). */
  [[nodiscard]] virtual KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const = 0;

 protected:
  uint32_t rdev_;
  const char* name_;
  int flags_;
};

/*
 * Block-device probe plugin. Registry holds drivers; probe_block() asks each
 * until one returns a BlockDevice.
 */
class BlockDriver {
 public:
  virtual ~BlockDriver() = default;
  [[nodiscard]] virtual const char* name() const = 0;
  [[nodiscard]] virtual std::unique_ptr<class BlockDevice> probe() = 0;
};

/* Discard writes; reads return EOF. Backing for /dev/null. */
class NullDevice final : public LoadedDevice {
 public:
  explicit NullDevice(int flags = 0);

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
};

/* Kernel CSPRNG for /dev/urandom and /dev/random (never blocks). */
class RandomDevice final : public LoadedDevice {
 public:
  RandomDevice(uint32_t rdev, const char* name, int flags = 0);

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
};
