#pragma once

#include "kresult.h"
#include "module.h"

#include <span>
#include <stdint.h>

/*
 * Load/unload ET_DYN kernel modules (.ko). Image is copied into PMM pages
 * at KERNEL_VA_BASE+PA; undefined symbols resolve via EXPORT_SYMBOL.
 */
namespace Kmod {
[[nodiscard]] KResult<Module*> load_image(std::span<const uint8_t> image);
[[nodiscard]] KResult<Module*> load_path(const char* path);
[[nodiscard]] KStatus unload(const char* name);
}  // namespace Kmod
