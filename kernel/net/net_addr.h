#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

/*
 * Ethernet and IP addresses as values. A short frame loads as a zero
 * address with the view marked failed, rather than reading past the buffer.
 * These types are trivial: kernel global constructors do not run, and a
 * value in BSS is the unspecified address.
 */

struct Mac {
  std::array<uint8_t, 6> bytes;

  static constexpr Mac broadcast() {
    Mac m{};
    for (uint8_t& b : m.bytes) {
      b = 0xff;
    }
    return m;
  }

  static constexpr Mac load(uint8_t const* p) {
    Mac m{};
    if (p == nullptr) {
      return m;
    }
    for (size_t i = 0; i < m.bytes.size(); i++) {
      m.bytes[i] = p[i];
    }
    return m;
  }

  static constexpr Mac load(std::span<const uint8_t> in, size_t off) {
    Mac m{};
    if (off > in.size() || in.size() - off < m.bytes.size()) {
      return m;
    }
    for (size_t i = 0; i < m.bytes.size(); i++) {
      m.bytes[i] = in[off + i];
    }
    return m;
  }

  constexpr void store(uint8_t* p) const {
    if (p == nullptr) {
      return;
    }
    for (size_t i = 0; i < bytes.size(); i++) {
      p[i] = bytes[i];
    }
  }

  constexpr void store(std::span<uint8_t> out, size_t off) const {
    if (off > out.size() || out.size() - off < bytes.size()) {
      return;
    }
    for (size_t i = 0; i < bytes.size(); i++) {
      out[off + i] = bytes[i];
    }
  }

  constexpr bool operator==(Mac const& o) const { return bytes == o.bytes; }
};

/* Host-endian IPv4, matching Ipv4::send. */
struct Addr4 {
  uint32_t host;

  constexpr bool unspecified() const { return host == 0; }
  constexpr bool loopback() const {
    return (host & 0xff000000u) == 0x7f000000u;
  }
  constexpr bool limited_broadcast() const { return host == 0xffffffffu; }
  constexpr bool same_net(Addr4 other, uint32_t mask) const {
    return (host & mask) == (other.host & mask);
  }
  constexpr bool operator==(Addr4 o) const { return host == o.host; }
};

/* Network-order IPv6. */
struct Addr6 {
  std::array<uint8_t, 16> bytes;

  static constexpr Addr6 load(uint8_t const* p) {
    Addr6 a{};
    if (p == nullptr) {
      return a;
    }
    for (size_t i = 0; i < a.bytes.size(); i++) {
      a.bytes[i] = p[i];
    }
    return a;
  }

  static constexpr Addr6 load(std::span<const uint8_t> in, size_t off) {
    Addr6 a{};
    if (off > in.size() || in.size() - off < a.bytes.size()) {
      return a;
    }
    for (size_t i = 0; i < a.bytes.size(); i++) {
      a.bytes[i] = in[off + i];
    }
    return a;
  }

  static constexpr Addr6 loopback_addr() {
    Addr6 a{};
    a.bytes[15] = 1;
    return a;
  }

  static constexpr Addr6 from_v4(uint32_t host) {
    Addr6 a{};
    a.bytes[10] = 0xff;
    a.bytes[11] = 0xff;
    a.bytes[12] = static_cast<uint8_t>(host >> 24);
    a.bytes[13] = static_cast<uint8_t>(host >> 16);
    a.bytes[14] = static_cast<uint8_t>(host >> 8);
    a.bytes[15] = static_cast<uint8_t>(host);
    return a;
  }

  /* fe80::/64 from an Ethernet address (flip the U/L bit, insert ff:fe). */
  static constexpr Addr6 link_local_from(Mac const& mac) {
    Addr6 a{};
    a.bytes[0] = 0xfe;
    a.bytes[1] = 0x80;
    a.bytes[8] = static_cast<uint8_t>(mac.bytes[0] ^ 0x02);
    a.bytes[9] = mac.bytes[1];
    a.bytes[10] = mac.bytes[2];
    a.bytes[11] = 0xff;
    a.bytes[12] = 0xfe;
    a.bytes[13] = mac.bytes[3];
    a.bytes[14] = mac.bytes[4];
    a.bytes[15] = mac.bytes[5];
    return a;
  }

  constexpr Addr6 solicited_node() const {
    Addr6 a{};
    a.bytes[0] = 0xff;
    a.bytes[1] = 0x02;
    a.bytes[11] = 0x01;
    a.bytes[12] = 0xff;
    a.bytes[13] = bytes[13];
    a.bytes[14] = bytes[14];
    a.bytes[15] = bytes[15];
    return a;
  }

  /* Ethernet multicast 33:33 plus the last four address bytes. */
  constexpr Mac ether_multicast() const {
    Mac m{};
    m.bytes[0] = 0x33;
    m.bytes[1] = 0x33;
    m.bytes[2] = bytes[12];
    m.bytes[3] = bytes[13];
    m.bytes[4] = bytes[14];
    m.bytes[5] = bytes[15];
    return m;
  }

  constexpr void store(uint8_t* p) const {
    if (p == nullptr) {
      return;
    }
    for (size_t i = 0; i < bytes.size(); i++) {
      p[i] = bytes[i];
    }
  }

  constexpr void store(std::span<uint8_t> out, size_t off) const {
    if (off > out.size() || out.size() - off < bytes.size()) {
      return;
    }
    for (size_t i = 0; i < bytes.size(); i++) {
      out[off + i] = bytes[i];
    }
  }

  constexpr bool operator==(Addr6 const& o) const { return bytes == o.bytes; }

  constexpr bool unspec() const {
    for (uint8_t b : bytes) {
      if (b != 0) {
        return false;
      }
    }
    return true;
  }

  constexpr bool loopback() const {
    for (size_t i = 0; i < 15; i++) {
      if (bytes[i] != 0) {
        return false;
      }
    }
    return bytes[15] == 1;
  }

  constexpr bool link_local() const {
    return bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80;
  }

  constexpr bool multicast() const { return bytes[0] == 0xff; }

  /* ff02::1. Bytes 2..14 are zero. */
  constexpr bool all_nodes() const {
    if (bytes[0] != 0xff || bytes[1] != 0x02 || bytes[15] != 1) {
      return false;
    }
    for (size_t i = 2; i < 15; i++) {
      if (bytes[i] != 0) {
        return false;
      }
    }
    return true;
  }

  constexpr bool v4_mapped() const {
    for (size_t i = 0; i < 10; i++) {
      if (bytes[i] != 0) {
        return false;
      }
    }
    return bytes[10] == 0xff && bytes[11] == 0xff;
  }

  constexpr uint32_t mapped_v4() const {
    return (static_cast<uint32_t>(bytes[12]) << 24) |
           (static_cast<uint32_t>(bytes[13]) << 16) |
           (static_cast<uint32_t>(bytes[14]) << 8) |
           static_cast<uint32_t>(bytes[15]);
  }

  constexpr bool prefix_eq(Addr6 const& prefix, uint8_t len) const {
    if (len > 128) {
      return false;
    }
    unsigned const full = len / 8;
    unsigned const rem = len % 8;
    for (unsigned i = 0; i < full; i++) {
      if (bytes[i] != prefix.bytes[i]) {
        return false;
      }
    }
    if (rem == 0) {
      return true;
    }
    uint8_t const mask = static_cast<uint8_t>(0xffu << (8 - rem));
    return (bytes[full] & mask) == (prefix.bytes[full] & mask);
  }

  /*
   * Copy |prefix|'s leading bits onto this address. Used when a router
   * advertisement forms an address in a prefix of 64 bits or less; the
   * interface id in the low half is left alone.
   */
  constexpr Addr6 with_prefix(Addr6 const& prefix, uint8_t len) const {
    Addr6 out = *this;
    unsigned const full = len / 8;
    for (unsigned i = 0; i < full && i < 8; i++) {
      out.bytes[i] = prefix.bytes[i];
    }
    if ((len % 8) != 0 && full < 8) {
      uint8_t const mask = static_cast<uint8_t>(0xffu << (8 - (len % 8)));
      out.bytes[full] = static_cast<uint8_t>((prefix.bytes[full] & mask) |
                                             (out.bytes[full] &
                                              static_cast<uint8_t>(~mask)));
    }
    return out;
  }
};

struct Checksum {
  static uint32_t add(uint32_t sum, std::span<const uint8_t> data) {
    for (size_t i = 0; i + 1 < data.size(); i += 2) {
      sum += static_cast<uint16_t>((static_cast<uint16_t>(data[i]) << 8) |
                                   data[i + 1]);
    }
    if ((data.size() & 1u) != 0) {
      sum += static_cast<uint16_t>(data.back()) << 8;
    }
    return sum;
  }

  static uint16_t fold(uint32_t sum) {
    while ((sum >> 16) != 0) {
      sum = (sum & 0xffffu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
  }

  static uint16_t of(std::span<const uint8_t> data) { return fold(add(0, data)); }

  /* IPv6 pseudo-header plus |data|. The checksum field in |data| is zero. */
  static uint16_t upper(Addr6 const& src, Addr6 const& dst, uint8_t next,
                        std::span<const uint8_t> data) {
    uint32_t sum = add(0, src.bytes);
    sum = add(sum, dst.bytes);
    uint32_t const len = static_cast<uint32_t>(data.size());
    std::array<uint8_t, 4> lenb{
        static_cast<uint8_t>(len >> 24),
        static_cast<uint8_t>(len >> 16),
        static_cast<uint8_t>(len >> 8),
        static_cast<uint8_t>(len),
    };
    sum = add(sum, lenb);
    std::array<uint8_t, 4> nh{0, 0, 0, next};
    sum = add(sum, nh);
    sum = add(sum, data);
    return fold(sum);
  }
};

/* A frame that records a read past its end instead of returning a wild value. */
class FrameView {
 public:
  explicit FrameView(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  [[nodiscard]] bool ok() const { return ok_; }
  [[nodiscard]] size_t size() const { return bytes_.size(); }

  [[nodiscard]] uint8_t u8(size_t off) {
    if (!fits(off, 1)) {
      return 0;
    }
    return bytes_[off];
  }

  [[nodiscard]] uint16_t be16(size_t off) {
    if (!fits(off, 2)) {
      return 0;
    }
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes_[off]) << 8) |
                                 bytes_[off + 1]);
  }

  [[nodiscard]] uint32_t be32(size_t off) {
    if (!fits(off, 4)) {
      return 0;
    }
    return (static_cast<uint32_t>(bytes_[off]) << 24) |
           (static_cast<uint32_t>(bytes_[off + 1]) << 16) |
           (static_cast<uint32_t>(bytes_[off + 2]) << 8) |
           static_cast<uint32_t>(bytes_[off + 3]);
  }

  [[nodiscard]] Mac mac(size_t off) {
    if (!fits(off, 6)) {
      return Mac{};
    }
    return Mac::load(bytes_, off);
  }

  [[nodiscard]] Addr6 addr6(size_t off) {
    if (!fits(off, 16)) {
      return Addr6{};
    }
    return Addr6::load(bytes_, off);
  }

 private:
  bool fits(size_t off, size_t n) {
    if (off > bytes_.size() || n > bytes_.size() - off) {
      ok_ = false;
      return false;
    }
    return true;
  }

  std::span<const uint8_t> bytes_;
  bool ok_ = true;
};

/* Writes that stop at the end of the buffer. */
class FrameBuf {
 public:
  explicit FrameBuf(std::span<uint8_t> bytes) : bytes_(bytes) {}

  [[nodiscard]] bool ok() const { return ok_; }

  void u8(size_t off, uint8_t v) {
    if (!fits(off, 1)) {
      return;
    }
    bytes_[off] = v;
  }

  void be16(size_t off, uint16_t v) {
    if (!fits(off, 2)) {
      return;
    }
    bytes_[off] = static_cast<uint8_t>(v >> 8);
    bytes_[off + 1] = static_cast<uint8_t>(v);
  }

  void be32(size_t off, uint32_t v) {
    if (!fits(off, 4)) {
      return;
    }
    bytes_[off] = static_cast<uint8_t>(v >> 24);
    bytes_[off + 1] = static_cast<uint8_t>(v >> 16);
    bytes_[off + 2] = static_cast<uint8_t>(v >> 8);
    bytes_[off + 3] = static_cast<uint8_t>(v);
  }

  void mac(size_t off, Mac const& m) {
    if (!fits(off, 6)) {
      return;
    }
    m.store(bytes_, off);
  }

  void addr6(size_t off, Addr6 const& a) {
    if (!fits(off, 16)) {
      return;
    }
    a.store(bytes_, off);
  }

  void copy(size_t off, std::span<const uint8_t> src) {
    if (src.empty()) {
      return;
    }
    if (!fits(off, src.size())) {
      return;
    }
    for (size_t i = 0; i < src.size(); i++) {
      bytes_[off + i] = src[i];
    }
  }

  void fill(size_t off, size_t n, uint8_t v) {
    if (n == 0) {
      return;
    }
    if (!fits(off, n)) {
      return;
    }
    for (size_t i = 0; i < n; i++) {
      bytes_[off + i] = v;
    }
  }

 private:
  bool fits(size_t off, size_t n) {
    if (off > bytes_.size() || n > bytes_.size() - off) {
      ok_ = false;
      return false;
    }
    return true;
  }

  std::span<uint8_t> bytes_;
  bool ok_ = true;
};

static_assert(Addr4{0x7f000001u}.loopback());
static_assert(!Addr4{0x0a000001u}.loopback());
static_assert(Addr4{0xffffffffu}.limited_broadcast());
static_assert(Addr4{0x0a00020fu}.same_net(Addr4{0x0a000201u}, 0xffffff00u));
static_assert(!Addr4{0x0a00020fu}.same_net(Addr4{0x0a010001u}, 0xffffff00u));
static_assert(Addr6{}.unspec());
static_assert(Addr6::loopback_addr().loopback());
static_assert(Addr6::from_v4(0x0a00020fu).v4_mapped());
static_assert(Addr6::from_v4(0x0a00020fu).mapped_v4() == 0x0a00020fu);
static_assert(Addr6::loopback_addr().prefix_eq(Addr6::loopback_addr(), 128));
