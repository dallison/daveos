// SPDX-License-Identifier: Apache-2.0
// Native Phaser messages in subspace slots.
//
// /davewm/events has one publisher (davewm) and one subscriber per window.
// A single publish is visible to every window. /davewm/requests is the
// other direction: each window publishes, davewm is the subscriber.
//
// Slots start small. The Phaser payload buffer is built in the slot, and
// its resizer grows the subspace channel when a message needs more room.

#pragma once

#include "client.h"
#include "proto/davewm.phaser.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

namespace davewm {

inline constexpr const char* kEventsChannel = "/davewm/events";
inline constexpr const char* kRequestsChannel = "/davewm/requests";
inline constexpr int kBusSlots = 64;
inline constexpr int64_t kBusInitialSlotSize = 4096;
inline constexpr int64_t kBusMaxSlotSize = 256 * 1024;

inline subspace::PublisherOptions bus_options() {
  subspace::PublisherOptions opts;
  opts.SetSlotSize(kBusInitialSlotSize)
      .SetNumSlots(kBusSlots)
      .SetMaxSlotSize(kBusMaxSlotSize)
      .SetReliable(true);
  return opts;
}

// Build |src| into a slot. The payload buffer's resizer calls back into
// subspace, which attaches a larger buffer and keeps the bytes already
// written. Subscribers CreateReadonly on the published image.
template <typename Msg>
bool publish_native(subspace::Publisher& pub, const Msg& src) {
  subspace::SlotSizeType initial = pub.SlotSize();
  if (initial < kBusInitialSlotSize) {
    initial = kBusInitialSlotSize;
  }
  auto span = pub.GetMessageBufferSpan(initial);
  if (!span || span->data() == nullptr ||
      span->size() < sizeof(::toolbelt::PayloadBuffer) ||
      span->size() > 0xffffffffu) {
    pub.CancelPublish();
    return false;
  }

  bool spilled = false;
  auto grow = [&pub, &spilled](::toolbelt::PayloadBuffer** buffer,
                               size_t old_size, size_t new_size) {
    void* saved = std::malloc(old_size);
    if (saved == nullptr) {
      std::abort();
    }
    std::memcpy(saved, *buffer, old_size);
    auto neu =
        pub.GetMessageBufferSpan(static_cast<subspace::SlotSizeType>(new_size));
    void* dest = nullptr;
    if (neu && neu->data() != nullptr && neu->size() >= new_size) {
      dest = neu->data();
    } else {
      dest = std::malloc(new_size);
      spilled = true;
    }
    if (dest == nullptr) {
      std::free(saved);
      std::abort();
    }
    std::memcpy(dest, saved, old_size);
    if (new_size > old_size) {
      std::memset(static_cast<char*>(dest) + old_size, 0, new_size - old_size);
    }
    std::free(saved);
    *buffer = reinterpret_cast<::toolbelt::PayloadBuffer*>(dest);
  };

  auto* pb = new (span->data()) ::toolbelt::PayloadBuffer(
      static_cast<uint32_t>(span->size()), grow, /*bitmap_allocator=*/false);
  ::toolbelt::PayloadBuffer::AllocateMainMessage(&pb, Msg::BinarySize());
  if (spilled || pb == nullptr || pb->message == 0) {
    if (spilled && pb != nullptr) {
      pb->~PayloadBuffer();
      std::free(pb);
    }
    pub.CancelPublish();
    return false;
  }
  ::phaser::InitializeRuntimeControl(&pb, Msg::MetadataTypeCount());
  if (spilled || pb == nullptr) {
    if (spilled && pb != nullptr) {
      pb->~PayloadBuffer();
      std::free(pb);
    }
    pub.CancelPublish();
    return false;
  }

  auto runtime = std::make_shared<::phaser::DynamicMutableMessageRuntime>(
      pb, [&spilled](void* p) {
        if (spilled) {
          std::free(p);
        }
      });
  Msg msg(runtime, pb->message);
  msg.template InstallMetadata<Msg>();
  if (absl::Status st = msg.CloneFrom(src); !st.ok() || spilled) {
    pub.CancelPublish();
    return false;
  }
  const size_t n = msg.Size();
  if (n == 0) {
    pub.CancelPublish();
    return false;
  }
  auto published = pub.PublishMessage(static_cast<int64_t>(n));
  return static_cast<bool>(published);
}

}  // namespace davewm
