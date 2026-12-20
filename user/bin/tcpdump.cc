/*
 * /bin/tcpdump — capture and decode Ethernet frames.
 *
 *   tcpdump [-i iface] [-c count] [-ennvx] [filter]
 *
 * Opens an AF_PACKET SOCK_RAW socket, binds it to an interface, and prints
 * ARP, IPv4, IPv6, ICMP, TCP, and UDP. Capture requires root.
 *
 *   -i iface   interface (default: virtio-net0, else eth0, else the first
 *              non-loopback name from getifaddrs)
 *   -c count   stop after COUNT packets
 *   -e         print Ethernet addresses
 *   -n         numeric addresses (always on; names are not resolved)
 *   -v         print extra header fields
 *   -x         hex dump each frame
 *
 * Filter words, joined by "and":
 *   arp ip ip6 icmp icmp6 tcp udp
 *   host A.B.C.D
 *   port N
 */
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr size_t kSnapLen = 65535;
constexpr size_t kEthHdr = 14;
constexpr uint16_t kEthIp = ETH_P_IP;
constexpr uint16_t kEthArp = ETH_P_ARP;
constexpr uint16_t kEthIp6 = ETH_P_IPV6;
constexpr uint8_t kIpIcmp = 1;
constexpr uint8_t kIpTcp = 6;
constexpr uint8_t kIpUdp = 17;
constexpr uint8_t kIp6Icmp = 58;
constexpr uint8_t kIp6Frag = 44;

struct CloseFd {
  void operator()(int* fd) const noexcept {
    if (fd == nullptr) {
      return;
    }
    if (*fd >= 0) {
      ::close(*fd);
    }
    delete fd;
  }
};

using UniqueFd = std::unique_ptr<int, CloseFd>;

[[nodiscard]] UniqueFd adopt_fd(int fd) {
  if (fd < 0) {
    return nullptr;
  }
  return UniqueFd(new int(fd));
}

[[nodiscard]] std::optional<uint64_t> parse_u64(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] constexpr uint16_t be16(std::span<const uint8_t> p, size_t off) {
  return static_cast<uint16_t>((p[off] << 8) | p[off + 1]);
}

[[nodiscard]] constexpr uint32_t be32(std::span<const uint8_t> p, size_t off) {
  return (static_cast<uint32_t>(p[off]) << 24) |
         (static_cast<uint32_t>(p[off + 1]) << 16) |
         (static_cast<uint32_t>(p[off + 2]) << 8) |
         static_cast<uint32_t>(p[off + 3]);
}

[[nodiscard]] std::string mac_text(std::span<const uint8_t> p, size_t off) {
  return std::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", p[off],
                     p[off + 1], p[off + 2], p[off + 3], p[off + 4],
                     p[off + 5]);
}

[[nodiscard]] std::string ipv4_text(uint32_t host) {
  return std::format("{}.{}.{}.{}", (host >> 24) & 0xff, (host >> 16) & 0xff,
                     (host >> 8) & 0xff, host & 0xff);
}

[[nodiscard]] std::string ipv6_text(std::span<const uint8_t> p, size_t off) {
  std::array<char, INET6_ADDRSTRLEN> buf{};
  if (::inet_ntop(AF_INET6, p.data() + off, buf.data(), buf.size()) ==
      nullptr) {
    return "?";
  }
  return std::string(buf.data());
}

[[nodiscard]] std::string stamp_now() {
  timespec ts{};
  if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    return "00:00:00.000000";
  }
  tm local{};
  time_t sec = ts.tv_sec;
  if (::localtime_r(&sec, &local) == nullptr) {
    return std::format("{}.{:06d}", ts.tv_sec, ts.tv_nsec / 1000);
  }
  return std::format("{:02d}:{:02d}:{:02d}.{:06d}", local.tm_hour, local.tm_min,
                     local.tm_sec, static_cast<int>(ts.tv_nsec / 1000));
}

class FrameView {
 public:
  explicit FrameView(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  [[nodiscard]] std::span<const uint8_t> bytes() const { return bytes_; }
  [[nodiscard]] size_t size() const { return bytes_.size(); }
  [[nodiscard]] bool has(size_t off, size_t n) const {
    return off + n <= bytes_.size();
  }

  [[nodiscard]] uint16_t ethertype() const {
    return has(0, kEthHdr) ? be16(bytes_, 12) : 0;
  }

  [[nodiscard]] std::span<const uint8_t> payload() const {
    return has(0, kEthHdr) ? bytes_.subspan(kEthHdr) : std::span<const uint8_t>{};
  }

 private:
  std::span<const uint8_t> bytes_;
};

struct Decode {
  std::string line;
  bool arp = false;
  bool ip = false;
  bool ip6 = false;
  bool icmp = false;
  bool icmp6 = false;
  bool tcp = false;
  bool udp = false;
  std::string src;
  std::string dst;
  uint16_t sport = 0;
  uint16_t dport = 0;
};

class Decoder {
 public:
  explicit Decoder(bool ethernet, bool verbose)
      : ethernet_(ethernet), verbose_(verbose) {}

  [[nodiscard]] Decode decode(const FrameView& frame) const {
    Decode out;
    if (frame.size() < kEthHdr) {
      out.line = std::format("truncated ethernet, length {}", frame.size());
      return out;
    }
    std::string prefix;
    if (ethernet_) {
      prefix = std::format("{} > {}, ethertype 0x{:04x}, ",
                           mac_text(frame.bytes(), 6),
                           mac_text(frame.bytes(), 0), frame.ethertype());
    }
    auto payload = frame.payload();
    switch (frame.ethertype()) {
      case kEthArp:
        out.arp = true;
        out.line = prefix + decode_arp(payload);
        break;
      case kEthIp:
        decode_ipv4(payload, out);
        out.line = prefix + out.line;
        break;
      case kEthIp6:
        decode_ipv6(payload, out);
        out.line = prefix + out.line;
        break;
      default:
        out.line = std::format("{}ethertype 0x{:04x}, length {}", prefix,
                               frame.ethertype(), frame.size());
        break;
    }
    return out;
  }

 private:
  bool ethernet_ = false;
  bool verbose_ = false;

  [[nodiscard]] std::string decode_arp(std::span<const uint8_t> p) const {
    if (p.size() < 28) {
      return std::format("ARP truncated, length {}", p.size());
    }
    uint16_t const op = be16(p, 6);
    uint32_t const spa = be32(p, 14);
    uint32_t const tpa = be32(p, 24);
    if (op == 1) {
      return std::format("ARP, Request who-has {} tell {}, length {}",
                         ipv4_text(tpa), ipv4_text(spa), p.size());
    }
    if (op == 2) {
      return std::format("ARP, Reply {} is-at {}, length {}", ipv4_text(spa),
                         mac_text(p, 8), p.size());
    }
    return std::format("ARP, opcode {}, length {}", op, p.size());
  }

  void decode_ipv4(std::span<const uint8_t> p, Decode& out) const {
    out.ip = true;
    if (p.size() < 20) {
      out.line = std::format("IP truncated, length {}", p.size());
      return;
    }
    size_t const ihl = static_cast<size_t>(p[0] & 0x0f) * 4;
    if (ihl < 20 || p.size() < ihl) {
      out.line = std::format("IP bad header, length {}", p.size());
      return;
    }
    uint16_t const total = be16(p, 2);
    uint8_t const proto = p[9];
    uint8_t const ttl = p[8];
    uint32_t const src = be32(p, 12);
    uint32_t const dst = be32(p, 16);
    out.src = ipv4_text(src);
    out.dst = ipv4_text(dst);
    auto upper = p.subspan(ihl);
    std::string extra;
    if (verbose_) {
      extra = std::format(" ttl {}, id {}, length {}", ttl, be16(p, 4), total);
    }
    if (proto == kIpIcmp) {
      out.icmp = true;
      out.line = decode_icmp(out.src, out.dst, upper, extra, false);
      return;
    }
    if (proto == kIpTcp) {
      out.tcp = true;
      out.line = decode_tcp(out.src, out.dst, upper, extra);
      return;
    }
    if (proto == kIpUdp) {
      out.udp = true;
      out.line = decode_udp(out.src, out.dst, upper, extra);
      return;
    }
    out.line = std::format("IP {} > {}: proto {}, length {}", out.src, out.dst,
                           proto, total);
  }

  void decode_ipv6(std::span<const uint8_t> p, Decode& out) const {
    out.ip6 = true;
    if (p.size() < 40) {
      out.line = std::format("IP6 truncated, length {}", p.size());
      return;
    }
    uint16_t const plen = be16(p, 4);
    uint8_t next = p[6];
    uint8_t const hop = p[7];
    out.src = ipv6_text(p, 8);
    out.dst = ipv6_text(p, 24);
    size_t off = 40;
    if (next == kIp6Frag && p.size() >= 48) {
      next = p[40];
      off = 48;
    }
    auto upper = off <= p.size() ? p.subspan(off) : std::span<const uint8_t>{};
    std::string extra;
    if (verbose_) {
      extra = std::format(" hop {}, length {}", hop, plen);
    }
    if (next == kIp6Icmp) {
      out.icmp6 = true;
      out.line = decode_icmp(out.src, out.dst, upper, extra, true);
      return;
    }
    if (next == kIpTcp) {
      out.tcp = true;
      out.line = decode_tcp(out.src, out.dst, upper, extra);
      return;
    }
    if (next == kIpUdp) {
      out.udp = true;
      out.line = decode_udp(out.src, out.dst, upper, extra);
      return;
    }
    out.line = std::format("IP6 {} > {}: next {}, length {}", out.src, out.dst,
                           next, plen);
  }

  [[nodiscard]] std::string decode_icmp(std::string_view src,
                                        std::string_view dst,
                                        std::span<const uint8_t> p,
                                        std::string_view extra,
                                        bool v6) const {
    std::string_view const ip = v6 ? "IP6" : "IP";
    if (p.size() < 8) {
      return std::format("{} {} > {}: ICMP truncated, length {}", ip, src, dst,
                         p.size());
    }
    uint8_t const type = p[0];
    uint8_t const code = p[1];
    uint16_t const id = be16(p, 4);
    uint16_t const seq = be16(p, 6);
    if ((!v6 && type == 8) || (v6 && type == 128)) {
      return std::format("{} {} > {}: ICMP echo request, id {}, seq {}, length {}{}",
                         ip, src, dst, id, seq, p.size(), extra);
    }
    if ((!v6 && type == 0) || (v6 && type == 129)) {
      return std::format("{} {} > {}: ICMP echo reply, id {}, seq {}, length {}{}",
                         ip, src, dst, id, seq, p.size(), extra);
    }
    if (v6 && type == 135) {
      return std::format("IP6 {} > {}: ICMP6 neighbor solicitation, length {}{}",
                         src, dst, p.size(), extra);
    }
    if (v6 && type == 136) {
      return std::format("IP6 {} > {}: ICMP6 neighbor advertisement, length {}{}",
                         src, dst, p.size(), extra);
    }
    return std::format("{} {} > {}: ICMP type {}, code {}, length {}{}", ip, src,
                       dst, type, code, p.size(), extra);
  }

  [[nodiscard]] std::string decode_tcp(std::string_view src, std::string_view dst,
                                       std::span<const uint8_t> p,
                                       std::string_view extra) const {
    if (p.size() < 20) {
      return std::format("IP {} > {}: TCP truncated, length {}", src, dst,
                         p.size());
    }
    uint16_t const sport = be16(p, 0);
    uint16_t const dport = be16(p, 2);
    uint8_t const flags = p[13];
    size_t const doff = static_cast<size_t>(p[12] >> 4) * 4;
    size_t const payload = p.size() > doff ? p.size() - doff : 0;
    std::string fl;
    auto add = [&](uint8_t bit, char c) {
      if ((flags & bit) != 0) {
        if (!fl.empty()) {
          fl.push_back('.');
        }
        fl.push_back(c);
      }
    };
    add(0x02, 'S');
    add(0x10, '.');
    add(0x01, 'F');
    add(0x04, 'R');
    add(0x08, 'P');
    if (fl.empty()) {
      fl = ".";
    }
    return std::format("IP {} .{} > {}.{}: Flags [{}], seq {}, length {}{}", src,
                       sport, dst, dport, fl, be32(p, 4), payload, extra);
  }

  [[nodiscard]] std::string decode_udp(std::string_view src, std::string_view dst,
                                       std::span<const uint8_t> p,
                                       std::string_view extra) const {
    if (p.size() < 8) {
      return std::format("IP {} > {}: UDP truncated, length {}", src, dst,
                         p.size());
    }
    uint16_t const sport = be16(p, 0);
    uint16_t const dport = be16(p, 2);
    uint16_t const ulen = be16(p, 4);
    size_t const payload = ulen >= 8 ? static_cast<size_t>(ulen - 8) : 0;
    return std::format("IP {} .{} > {}.{}: UDP, length {}{}", src, sport, dst,
                       dport, payload, extra);
  }
};

class Filter {
 public:
  [[nodiscard]] static std::expected<Filter, std::string> parse(
      std::span<const std::string_view> words) {
    Filter f;
    for (size_t i = 0; i < words.size(); i++) {
      std::string_view w = words[i];
      if (w == "and" || w == "&&") {
        continue;
      }
      if (w == "arp") {
        f.arp_ = true;
        continue;
      }
      if (w == "ip") {
        f.ip_ = true;
        continue;
      }
      if (w == "ip6") {
        f.ip6_ = true;
        continue;
      }
      if (w == "icmp") {
        f.icmp_ = true;
        continue;
      }
      if (w == "icmp6") {
        f.icmp6_ = true;
        continue;
      }
      if (w == "tcp") {
        f.tcp_ = true;
        continue;
      }
      if (w == "udp") {
        f.udp_ = true;
        continue;
      }
      if (w == "host" || w == "port") {
        if (i + 1 >= words.size()) {
          return std::unexpected(std::format("{} needs a value", w));
        }
        std::string_view v = words[++i];
        if (w == "host") {
          f.host_ = std::string(v);
        } else {
          auto n = parse_u64(v);
          if (!n || *n == 0 || *n > 65535) {
            return std::unexpected("bad port");
          }
          f.port_ = static_cast<uint16_t>(*n);
        }
        continue;
      }
      return std::unexpected(std::format("unknown filter '{}'", w));
    }
    return f;
  }

  [[nodiscard]] bool match(const Decode& d) const {
    bool const proto = arp_ || ip_ || ip6_ || icmp_ || icmp6_ || tcp_ || udp_;
    if (proto) {
      bool ok = false;
      ok = ok || (arp_ && d.arp);
      ok = ok || (ip_ && d.ip);
      ok = ok || (ip6_ && d.ip6);
      ok = ok || (icmp_ && d.icmp);
      ok = ok || (icmp6_ && d.icmp6);
      ok = ok || (tcp_ && d.tcp);
      ok = ok || (udp_ && d.udp);
      if (!ok) {
        return false;
      }
    }
    if (!host_.empty() && d.src != host_ && d.dst != host_) {
      return false;
    }
    if (port_ != 0 && d.sport != port_ && d.dport != port_) {
      return false;
    }
    return true;
  }

 private:
  bool arp_ = false;
  bool ip_ = false;
  bool ip6_ = false;
  bool icmp_ = false;
  bool icmp6_ = false;
  bool tcp_ = false;
  bool udp_ = false;
  std::string host_;
  uint16_t port_ = 0;
};

class CaptureSock {
 public:
  [[nodiscard]] static std::expected<CaptureSock, std::string> open(
      std::string_view iface) {
    unsigned const ifindex = ::if_nametoindex(std::string(iface).c_str());
    if (ifindex == 0) {
      return std::unexpected(std::format("unknown interface {}", iface));
    }
    int const fd =
        ::socket(AF_PACKET, SOCK_RAW, static_cast<int>(htons(ETH_P_ALL)));
    if (fd < 0) {
      return std::unexpected("socket(AF_PACKET) failed (need root?)");
    }
    CaptureSock cap;
    cap.fd_ = adopt_fd(fd);
    cap.iface_ = std::string(iface);
    sockaddr_ll addr{};
    addr.sll_family = AF_PACKET;
    addr.sll_protocol = htons(ETH_P_ALL);
    addr.sll_ifindex = static_cast<int>(ifindex);
    if (::bind(*cap.fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
        0) {
      return std::unexpected(std::format("bind {} failed", iface));
    }
    return cap;
  }

  [[nodiscard]] int fd() const { return fd_ ? *fd_ : -1; }
  [[nodiscard]] const std::string& iface() const { return iface_; }

  [[nodiscard]] std::expected<size_t, std::string> recv(
      std::span<uint8_t> buf) const {
    ssize_t const n = ::recv(fd(), buf.data(), buf.size(), 0);
    if (n < 0) {
      return std::unexpected("recv failed");
    }
    return static_cast<size_t>(n);
  }

 private:
  UniqueFd fd_;
  std::string iface_;
};

class Tcpdump {
 public:
  struct Options {
    std::string iface;
    unsigned count = 0;
    bool ethernet = false;
    bool verbose = false;
    bool hex = false;
    std::vector<std::string_view> filter_words;
  };

  static void usage() {
    std::println("usage: tcpdump [-i iface] [-c count] [-ennvx] [filter]");
    std::println("  filter: arp ip ip6 icmp icmp6 tcp udp host A port N");
  }

  [[nodiscard]] static std::optional<Options> parse(
      std::span<char*> args) {
    Options o;
    for (size_t i = 1; i < args.size(); i++) {
      std::string_view a = args[i];
      if (a == "-h" || a == "--help") {
        usage();
        return std::nullopt;
      }
      if (a == "-i") {
        if (i + 1 >= args.size()) {
          usage();
          return std::nullopt;
        }
        o.iface = args[++i];
        continue;
      }
      if (a == "-c") {
        if (i + 1 >= args.size()) {
          usage();
          return std::nullopt;
        }
        auto v = parse_u64(args[++i]);
        if (!v || *v == 0) {
          usage();
          return std::nullopt;
        }
        o.count = static_cast<unsigned>(*v);
        continue;
      }
      if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
        for (size_t k = 1; k < a.size(); k++) {
          switch (a[k]) {
            case 'e':
              o.ethernet = true;
              break;
            case 'n':
              break;
            case 'v':
              o.verbose = true;
              break;
            case 'x':
              o.hex = true;
              break;
            default:
              usage();
              return std::nullopt;
          }
        }
        continue;
      }
      o.filter_words.push_back(a);
    }
    if (o.iface.empty()) {
      o.iface = default_iface();
    }
    return o;
  }

  explicit Tcpdump(Options opt) : opt_(std::move(opt)) {}

  [[nodiscard]] int run() {
    auto filter = Filter::parse(opt_.filter_words);
    if (!filter) {
      std::println(stderr, "tcpdump: {}", filter.error());
      return 1;
    }
    auto cap = CaptureSock::open(opt_.iface);
    if (!cap) {
      std::println(stderr, "tcpdump: {}", cap.error());
      return 1;
    }
    Decoder decoder(opt_.ethernet, opt_.verbose);
    std::println(stderr,
                 "tcpdump: listening on {}, link-type EN10MB, capture size {} "
                 "bytes",
                 cap->iface(), kSnapLen);

    std::vector<uint8_t> buf(kSnapLen);
    unsigned seen = 0;
    unsigned printed = 0;
    while (opt_.count == 0 || printed < opt_.count) {
      auto n = cap->recv(buf);
      if (!n) {
        std::println(stderr, "tcpdump: {}", n.error());
        return 1;
      }
      seen++;
      FrameView frame(std::span<const uint8_t>(buf.data(), *n));
      Decode d = decoder.decode(frame);
      fill_ports(frame, d);
      if (!filter->match(d)) {
        continue;
      }
      std::println("{} {}", stamp_now(), d.line);
      if (opt_.hex) {
        print_hex(frame.bytes());
      }
      printed++;
    }
    std::println(stderr, "{} packets captured", seen);
    std::println(stderr, "{} packets printed", printed);
    return 0;
  }

 private:
  Options opt_;

  [[nodiscard]] static std::string default_iface() {
    if (::if_nametoindex("virtio-net0") != 0) {
      return "virtio-net0";
    }
    if (::if_nametoindex("eth0") != 0) {
      return "eth0";
    }
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) == 0 && list != nullptr) {
      std::string pick;
      for (ifaddrs* p = list; p != nullptr; p = p->ifa_next) {
        if (p->ifa_name == nullptr) {
          continue;
        }
        std::string_view name = p->ifa_name;
        if (name == "lo") {
          continue;
        }
        pick = std::string(name);
        break;
      }
      ::freeifaddrs(list);
      if (!pick.empty()) {
        return pick;
      }
    }
    return "lo";
  }

  static void fill_ports(const FrameView& frame, Decode& d) {
    auto payload = frame.payload();
    std::span<const uint8_t> upper;
    if (d.ip && payload.size() >= 20) {
      size_t const ihl = static_cast<size_t>(payload[0] & 0x0f) * 4;
      if (ihl >= 20 && payload.size() >= ihl) {
        upper = payload.subspan(ihl);
      }
    } else if (d.ip6 && payload.size() >= 40) {
      size_t off = 40;
      if (payload[6] == kIp6Frag && payload.size() >= 48) {
        off = 48;
      }
      if (payload.size() >= off) {
        upper = payload.subspan(off);
      }
    }
    if ((d.tcp || d.udp) && upper.size() >= 4) {
      d.sport = be16(upper, 0);
      d.dport = be16(upper, 2);
    }
  }

  static void print_hex(std::span<const uint8_t> bytes) {
    for (size_t i = 0; i < bytes.size(); i += 16) {
      std::string line = std::format("\t0x{:04x}: ", i);
      size_t const n = bytes.size() - i < 16 ? bytes.size() - i : 16;
      for (size_t j = 0; j < n; j++) {
        line += std::format("{:02x} ", bytes[i + j]);
      }
      std::println("{}", line);
    }
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::span<char*> args(argv, static_cast<size_t>(argc));
  for (size_t i = 1; i < args.size(); i++) {
    std::string_view a = args[i];
    if (a == "-h" || a == "--help") {
      Tcpdump::usage();
      return 0;
    }
  }
  auto opt = Tcpdump::parse(args);
  if (!opt) {
    return 1;
  }
  return Tcpdump(*opt).run();
}
