#pragma once

/*
 * Split-buffer metadata and userland allocator callbacks.
 * Prefix stays in Subspace SHM; payloads may come from allocate/map.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace subspace {

struct SplitBufferMetadata {
  std::string channel_name;
  uint64_t session_id = 0;
  uint32_t buffer_index = 0;
  uint32_t slot_id = 0;
  bool is_prefix = false;
  uint64_t full_size = 0;
  uint64_t allocation_size = 0;
  uintptr_t handle = 0;
};

struct SplitBufferMapping {
  uintptr_t handle = 0;
  void* address = nullptr;
  size_t size = 0;
  void* private_data = nullptr;
  int fd = -1;
};

struct SplitBufferCallbacks {
  std::function<bool(const SplitBufferMetadata& metadata,
                     SplitBufferMapping* mapping)>
      allocate;
  std::function<bool(const SplitBufferMetadata& metadata,
                     SplitBufferMapping* mapping)>
      map;
  std::function<bool(const SplitBufferMetadata& metadata,
                     const SplitBufferMapping& mapping)>
      unmap;
  std::function<bool(const SplitBufferMetadata& metadata,
                     const SplitBufferMapping& mapping)>
      free;
};

}  // namespace subspace
