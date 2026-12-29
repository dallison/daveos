#pragma once

#include "block.h"
#include "kresult.h"
#include "loaded_device.h"

#include <cstddef>
#include <memory>
#include <stdint.h>

struct Module;

namespace DevRegistry {

/* Take ownership of a character-device prototype (LoadedDevice::open factory). */
[[nodiscard]] KStatus add(std::unique_ptr<LoadedDevice> prototype,
                          Module* owner = nullptr);
void remove(uint32_t rdev, Module* owner = nullptr);
void remove_module_devices(Module* owner);
[[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(uint32_t rdev,
                                                           int flags);

[[nodiscard]] size_t chr_count();
[[nodiscard]] LoadedDevice* chr_at(size_t index);
[[nodiscard]] LoadedDevice* chr_by_name(const char* name);

[[nodiscard]] KStatus add_block(std::unique_ptr<BlockDriver> driver);
void remove_block(const char* name);
/* First successful BlockDriver::probe wins (LIFO registration order). */
[[nodiscard]] std::unique_ptr<BlockDevice> probe_block();

[[nodiscard]] size_t block_driver_count();
[[nodiscard]] BlockDriver* block_driver_at(size_t index);

}  // namespace DevRegistry
