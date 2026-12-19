#pragma once

/*
 * Publisher / Subscriber options matching the upstream Subspace API shape
 * for the DaveOS-supported subset (local rings; no bridge/tunnel/mux).
 */

#include "split_buffer.h"

#include <cstdint>
#include <string>

namespace subspace {

using SlotSizeType = int64_t;

struct PublisherOptions {
  SlotSizeType SlotSize() const { return slot_size; }
  int32_t NumSlots() const { return num_slots; }
  PublisherOptions& SetSlotSize(SlotSizeType size) {
    slot_size = size;
    return *this;
  }
  PublisherOptions& SetNumSlots(int32_t num) {
    num_slots = num;
    return *this;
  }
  PublisherOptions& SetReliable(bool v) {
    reliable = v;
    return *this;
  }
  PublisherOptions& SetFixedSize(bool v) {
    fixed_size = v;
    return *this;
  }
  PublisherOptions& SetType(std::string t) {
    type = std::move(t);
    return *this;
  }
  PublisherOptions& SetMaxSlotSize(SlotSizeType size) {
    max_slot_size = size;
    return *this;
  }
  PublisherOptions& SetNotifyRetirement(bool v) {
    notify_retirement = v;
    return *this;
  }
  PublisherOptions& SetChecksum(bool v) {
    checksum = v;
    return *this;
  }
  PublisherOptions& SetChecksumSize(int32_t size) {
    checksum_size = size;
    return *this;
  }
  PublisherOptions& SetMetadataSize(int32_t size) {
    metadata_size = size;
    return *this;
  }
  PublisherOptions& SetMaxOutstandingSlotLeases(int32_t n) {
    max_outstanding_slot_leases = n;
    return *this;
  }
  PublisherOptions& SetUseSplitBuffers(bool v) {
    use_split_buffers = v;
    return *this;
  }
  PublisherOptions& SetActivate(bool v) {
    activate = v;
    return *this;
  }
  PublisherOptions& SetSplitBufferCallbacks(SplitBufferCallbacks cb) {
    split_callbacks = std::move(cb);
    use_split_buffers = true;
    return *this;
  }

  [[nodiscard]] bool IsReliable() const { return reliable; }
  [[nodiscard]] bool IsFixedSize() const { return fixed_size; }
  [[nodiscard]] SlotSizeType MaxSlotSize() const { return max_slot_size; }
  [[nodiscard]] bool NotifyRetirement() const { return notify_retirement; }
  [[nodiscard]] bool Checksum() const { return checksum; }
  [[nodiscard]] int32_t ChecksumSize() const { return checksum_size; }
  [[nodiscard]] int32_t MetadataSize() const { return metadata_size; }
  [[nodiscard]] int32_t MaxOutstandingSlotLeases() const {
    return max_outstanding_slot_leases;
  }
  [[nodiscard]] bool UseSplitBuffers() const { return use_split_buffers; }
  [[nodiscard]] bool Activate() const { return activate; }
  [[nodiscard]] const SplitBufferCallbacks& GetSplitBufferCallbacks() const {
    return split_callbacks;
  }
  [[nodiscard]] const std::string& Type() const { return type; }

  SlotSizeType slot_size = 0;
  int32_t num_slots = 0;
  SlotSizeType max_slot_size = 0;
  bool reliable = false; /* Unreliable unless SetReliable(true). */
  bool fixed_size = false;
  bool notify_retirement = false;
  bool checksum = false;
  int32_t checksum_size = 0; /* 0 with checksum => 4 */
  int32_t metadata_size = 0;
  int32_t max_outstanding_slot_leases = 1;
  bool use_split_buffers = false;
  bool activate = false;
  SplitBufferCallbacks split_callbacks;
  std::string type;
};

struct SubscriberOptions {
  SubscriberOptions& SetReliable(bool v) {
    reliable = v;
    return *this;
  }
  SubscriberOptions& SetType(std::string t) {
    type = std::move(t);
    return *this;
  }
  SubscriberOptions& SetChecksum(bool v) {
    checksum = v;
    return *this;
  }
  SubscriberOptions& SetPassChecksumErrors(bool v) {
    pass_checksum_errors = v;
    return *this;
  }
  SubscriberOptions& SetKeepActiveMessage(bool v) {
    keep_active_message = v;
    return *this;
  }
  SubscriberOptions& SetPassActivation(bool v) {
    pass_activation = v;
    return *this;
  }
  SubscriberOptions& SetSplitBufferCallbacks(SplitBufferCallbacks cb) {
    split_callbacks = std::move(cb);
    return *this;
  }

  [[nodiscard]] bool IsReliable() const { return reliable; }
  [[nodiscard]] bool Checksum() const { return checksum; }
  [[nodiscard]] bool PassChecksumErrors() const { return pass_checksum_errors; }
  [[nodiscard]] bool KeepActiveMessage() const { return keep_active_message; }
  [[nodiscard]] bool PassActivation() const { return pass_activation; }
  [[nodiscard]] const SplitBufferCallbacks& GetSplitBufferCallbacks() const {
    return split_callbacks;
  }
  [[nodiscard]] const std::string& Type() const { return type; }

  bool reliable = false; /* Unreliable unless SetReliable(true). */
  bool checksum = false;
  bool pass_checksum_errors = false;
  bool keep_active_message = false;
  bool pass_activation = false;
  SplitBufferCallbacks split_callbacks;
  std::string type;
};

enum class ReadMode {
  kReadNext,
  kReadNewest,
};

enum class ClearTrigger {
  kClearTrigger,
  kNoClearTrigger,
};

}  // namespace subspace
