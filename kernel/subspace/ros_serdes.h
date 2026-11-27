#pragma once

/*
 * ROS1-style serialization for Subspace control messages.
 * Little-endian scalars, uint32 length-prefixed string/bytes/arrays.
 * No versioning — kernel and userland share one schema.
 */

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace subspace::ros {

class Writer {
 public:
  Writer(uint8_t* buf, size_t cap) : cur_(buf), begin_(buf), end_(buf + cap) {}

  [[nodiscard]] size_t size() const {
    return static_cast<size_t>(cur_ - begin_);
  }
  [[nodiscard]] size_t remaining() const {
    return static_cast<size_t>(end_ - cur_);
  }

  template <class T>
  [[nodiscard]] KStatus write_pod(T v) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (remaining() < sizeof(T)) {
      return kerr(KError::Nomem);
    }
    std::memcpy(cur_, &v, sizeof(T));
    cur_ += sizeof(T);
    return kok();
  }

  [[nodiscard]] KStatus write_bytes(const void* data, size_t len) {
    if (remaining() < len) {
      return kerr(KError::Nomem);
    }
    if (len != 0) {
      std::memcpy(cur_, data, len);
    }
    cur_ += len;
    return kok();
  }

  [[nodiscard]] KStatus write_string(std::string_view s) {
    if (s.size() > 0xffffffffu) {
      return kerr(KError::Inval);
    }
    if (auto st = write_pod(static_cast<uint32_t>(s.size())); !st) {
      return st;
    }
    return write_bytes(s.data(), s.size());
  }

  [[nodiscard]] KStatus write_byte_vec(const std::vector<uint8_t>& v) {
    if (v.size() > 0xffffffffu) {
      return kerr(KError::Inval);
    }
    if (auto st = write_pod(static_cast<uint32_t>(v.size())); !st) {
      return st;
    }
    return write_bytes(v.data(), v.size());
  }

  template <class T>
  [[nodiscard]] KStatus write_pod_vec(const std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (v.size() > 0xffffffffu) {
      return kerr(KError::Inval);
    }
    if (auto st = write_pod(static_cast<uint32_t>(v.size())); !st) {
      return st;
    }
    return write_bytes(v.data(), v.size() * sizeof(T));
  }

 private:
  uint8_t* cur_;
  uint8_t* begin_;
  uint8_t* end_;
};

class Reader {
 public:
  Reader(const uint8_t* buf, size_t len)
      : cur_(buf), end_(buf + len) {}

  [[nodiscard]] size_t remaining() const {
    return static_cast<size_t>(end_ - cur_);
  }

  template <class T>
  [[nodiscard]] KStatus read_pod(T* out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (remaining() < sizeof(T)) {
      return kerr(KError::Inval);
    }
    std::memcpy(out, cur_, sizeof(T));
    cur_ += sizeof(T);
    return kok();
  }

  [[nodiscard]] KStatus read_bytes(void* out, size_t len) {
    if (remaining() < len) {
      return kerr(KError::Inval);
    }
    if (len != 0) {
      std::memcpy(out, cur_, len);
    }
    cur_ += len;
    return kok();
  }

  [[nodiscard]] KStatus read_string(std::string* out) {
    uint32_t n = 0;
    if (auto st = read_pod(&n); !st) {
      return st;
    }
    if (remaining() < n) {
      return kerr(KError::Inval);
    }
    out->assign(reinterpret_cast<const char*>(cur_), n);
    cur_ += n;
    return kok();
  }

  [[nodiscard]] KStatus read_byte_vec(std::vector<uint8_t>* out) {
    uint32_t n = 0;
    if (auto st = read_pod(&n); !st) {
      return st;
    }
    if (remaining() < n) {
      return kerr(KError::Inval);
    }
    out->assign(cur_, cur_ + n);
    cur_ += n;
    return kok();
  }

  template <class T>
  [[nodiscard]] KStatus read_pod_vec(std::vector<T>* out) {
    static_assert(std::is_trivially_copyable_v<T>);
    uint32_t n = 0;
    if (auto st = read_pod(&n); !st) {
      return st;
    }
    size_t bytes = static_cast<size_t>(n) * sizeof(T);
    if (remaining() < bytes) {
      return kerr(KError::Inval);
    }
    out->resize(n);
    if (n != 0) {
      std::memcpy(out->data(), cur_, bytes);
    }
    cur_ += bytes;
    return kok();
  }

 private:
  const uint8_t* cur_;
  const uint8_t* end_;
};

}  // namespace subspace::ros
