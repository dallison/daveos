#pragma once

/*
 * Subspace client/server wire codec (ASIL-compatible).
 *
 * Requests and responses are native Phaser payloads: message.Data() /
 * ByteSizeLong(). DaveOS syscalls pass the length as an argument (no
 * on-wire length prefix). Socket transports prepend a 4-byte length;
 * leave room with kServerWireHeaderSize when copying into a stream buffer.
 *
 * Variable (dynamic) PayloadBuffers are supported first. Fixed-buffer
 * policies can be added later without changing the wire bytes.
 *
 * Fallible APIs use std::expected (not Abseil). Phaser still speaks a
 * freestanding absl::Status at CloneFrom; that is converted here.
 */

#include "phaser/runtime/wireformat.h"
#include "proto/subspace.phaser.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <utility>
#include <vector>

namespace subspace {

inline constexpr size_t kServerWireHeaderSize = sizeof(uint32_t);
inline constexpr size_t kServerWireHeaderPad =
    (8 - (kServerWireHeaderSize % 8)) % 8;

enum class WireError : int {
  InvalidArgument = 1,
  ResourceExhausted = 2,
};

template <typename T>
using WireResult = std::expected<T, WireError>;

using WireStatus = std::expected<void, WireError>;

/*
 * Growable message + wire storage. Default Phaser messages own a variable
 * PayloadBuffer; the wire vector grows to fit each serialize.
 */
class DynamicServerWireBuffers {
 public:
  static constexpr bool kErrorMessages = true;

  phaser::Request NewRequest() { return phaser::Request(); }

  phaser::Response NewResponse() { return phaser::Response(); }

  char* Wire(size_t length) {
    wire_.resize(kServerWireHeaderSize + length);
    return wire_.data();
  }

 private:
  std::vector<char> wire_;
};

template <typename Buffers>
class ServerWire {
 public:
  ServerWire() = default;
  explicit ServerWire(Buffers buffers) : buffers_(std::move(buffers)) {}

  phaser::Request NewRequest() { return buffers_.NewRequest(); }
  phaser::Response NewResponse() { return buffers_.NewResponse(); }

  /* Copy native Phaser payload; returns payload byte count. */
  WireResult<size_t> Serialize(const phaser::Request& request) {
    return CopyPayload(request);
  }
  WireResult<size_t> Serialize(const phaser::Response& response) {
    return CopyPayload(response);
  }

  char* Payload() const { return payload_; }

  char* ResponseBuffer(size_t length) {
    char* wire = buffers_.Wire(length);
    return wire == nullptr ? nullptr : wire + kServerWireHeaderSize;
  }

  static WireStatus Decode(const char* data, size_t length,
                           phaser::Response& response) {
    return LoadPayload(data, length, response);
  }
  static WireStatus Decode(const char* data, size_t length,
                           phaser::Request& request) {
    return LoadPayload(data, length, request);
  }

 private:
  template <typename Message>
  WireResult<size_t> CopyPayload(const Message& message) {
    const void* data = message.Data();
    const size_t length = message.ByteSizeLong();
    if (length != 0 && data == nullptr) {
      return std::unexpected(WireError::ResourceExhausted);
    }
    char* wire = buffers_.Wire(length);
    if (wire == nullptr) {
      return std::unexpected(WireError::ResourceExhausted);
    }
    payload_ = wire + kServerWireHeaderSize;
    if (length != 0) {
      std::memcpy(payload_, data, length);
    }
    return length;
  }

  template <typename Message>
  static WireStatus LoadPayload(const char* data, size_t length,
                                Message& message) {
    if (data == nullptr ||
        !::phaser::internal::IsStructurallyValidPhaser(
            absl::Span<const char>(data, length))) {
      return std::unexpected(WireError::InvalidArgument);
    }
    Message view = Message::CreateReadonly(data, length);
    message.Clear();
    if (absl::Status status = message.CloneFrom(view); !status.ok()) {
      message.Clear();
      if (!status.message().empty()) {
        return std::unexpected(WireError::InvalidArgument);
      }
      return std::unexpected(WireError::ResourceExhausted);
    }
    return {};
  }

  Buffers buffers_;
  char* payload_ = nullptr;
};

}  // namespace subspace
