/*
 * /sbin/ntpdate — SNTP client (RFC 4330).
 *
 *   ntpdate [-q] [-s] [--retry N] [--stay] [server ...]
 *
 * Queries one or more NTP servers over UDP/123, picks the first good
 * reply, and steps CLOCK_REALTIME (root only). -q prints the offset
 * without setting the clock. -s is the default (set). Servers default to
 * the first `server` line in /etc/ntp.conf, else pool.ntp.org.
 * --retry N tries up to N times, two seconds apart, so FlightDirector can
 * start this beside DHCP. --stay waits to be killed after the last try.
 */
#include "adastra_notify.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kNtpUnixDelta = 2208988800u;  // 1900 → 1970
constexpr int kNtpPort = 123;
constexpr int kTimeoutMs = 3000;
constexpr int kRetries = 3;
constexpr std::string_view kDefaultServer = "pool.ntp.org";
constexpr std::string_view kConfPath = "/etc/ntp.conf";

[[nodiscard]] constexpr int64_t timespec_to_ns(const timespec& ts) {
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000ll + ts.tv_nsec;
}

[[nodiscard]] timespec ns_to_timespec(int64_t ns) {
  timespec ts{};
  ts.tv_sec = static_cast<time_t>(ns / 1'000'000'000ll);
  ts.tv_nsec = static_cast<long>(ns % 1'000'000'000ll);
  if (ts.tv_nsec < 0) {
    ts.tv_sec -= 1;
    ts.tv_nsec += 1'000'000'000L;
  }
  return ts;
}

class NtpTimestamp {
 public:
  uint32_t seconds = 0;
  uint32_t fraction = 0;

  [[nodiscard]] static NtpTimestamp from_timespec(const timespec& ts) {
    NtpTimestamp stamp;
    stamp.seconds = static_cast<uint32_t>(ts.tv_sec) + kNtpUnixDelta;
    stamp.fraction = ns_to_frac(ts.tv_nsec);
    return stamp;
  }

  [[nodiscard]] static NtpTimestamp from_network(uint32_t sec_be,
                                                 uint32_t frac_be) {
    return NtpTimestamp{ntohl(sec_be), ntohl(frac_be)};
  }

  [[nodiscard]] int64_t to_unix_ns() const {
    const int64_t unix_sec =
        static_cast<int64_t>(seconds) - static_cast<int64_t>(kNtpUnixDelta);
    return unix_sec * 1'000'000'000ll + frac_to_ns(fraction);
  }

  void store_network(uint32_t& sec_be, uint32_t& frac_be) const {
    sec_be = htonl(seconds);
    frac_be = htonl(fraction);
  }

 private:
  [[nodiscard]] static uint32_t ns_to_frac(int64_t nsec) {
    if (nsec < 0) {
      nsec = 0;
    }
    if (nsec >= 1'000'000'000ll) {
      nsec = 999'999'999ll;
    }
    return static_cast<uint32_t>((static_cast<uint64_t>(nsec) << 32) /
                                 1'000'000'000ull);
  }

  [[nodiscard]] static int64_t frac_to_ns(uint32_t frac) {
    return static_cast<int64_t>(
        (static_cast<uint64_t>(frac) * 1'000'000'000ull) >> 32);
  }
};

class NtpPacket {
 public:
  uint8_t li_vn_mode = 0;
  uint8_t stratum = 0;
  uint8_t poll = 0;
  uint8_t precision = 0;
  uint32_t root_delay = 0;
  uint32_t root_dispersion = 0;
  uint32_t ref_id = 0;
  uint32_t ref_sec = 0;
  uint32_t ref_frac = 0;
  uint32_t orig_sec = 0;
  uint32_t orig_frac = 0;
  uint32_t rx_sec = 0;
  uint32_t rx_frac = 0;
  uint32_t tx_sec = 0;
  uint32_t tx_frac = 0;

  [[nodiscard]] static NtpPacket client_request(const NtpTimestamp& originate) {
    NtpPacket packet{};
    packet.li_vn_mode = 0x1b;  // LI=0, VN=3, mode=client
    originate.store_network(packet.tx_sec, packet.tx_frac);
    return packet;
  }

  [[nodiscard]] uint8_t mode() const { return li_vn_mode & 0x7u; }

  [[nodiscard]] bool is_usable_reply() const {
    const uint8_t m = mode();
    return (m == 4 || m == 5) && stratum != 0 && tx_sec != 0;
  }

  [[nodiscard]] NtpTimestamp receive_stamp() const {
    return NtpTimestamp::from_network(rx_sec, rx_frac);
  }

  [[nodiscard]] NtpTimestamp transmit_stamp() const {
    return NtpTimestamp::from_network(tx_sec, tx_frac);
  }
};
static_assert(sizeof(NtpPacket) == 48);

struct Sample {
  int64_t offset_ns = 0;
  int64_t delay_ns = 0;
  std::string server;
};

class NtpConfig {
 public:
  [[nodiscard]] static std::vector<std::string> servers_from_file(
      std::string_view path = kConfPath) {
    std::vector<std::string> servers;
    const int fd = open(std::string(path).c_str(), O_RDONLY);
    if (fd < 0) {
      return servers;
    }
    std::array<char, 1024> buf{};
    const ssize_t n = read(fd, buf.data(), buf.size() - 1);
    close(fd);
    if (n <= 0) {
      return servers;
    }
    buf[static_cast<size_t>(n)] = '\0';

    for (std::string_view text{buf.data(), static_cast<size_t>(n)};
         !text.empty();) {
      const auto nl = text.find('\n');
      const std::string_view line =
          nl == std::string_view::npos ? text : text.substr(0, nl);
      text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);

      auto trimmed = line;
      while (!trimmed.empty() &&
             (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.remove_prefix(1);
      }
      if (trimmed.empty() || trimmed.front() == '#') {
        continue;
      }
      if (!trimmed.starts_with("server")) {
        continue;
      }
      trimmed.remove_prefix(6);
      if (trimmed.empty() || (trimmed.front() != ' ' && trimmed.front() != '\t')) {
        continue;
      }
      while (!trimmed.empty() &&
             (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.remove_prefix(1);
      }
      size_t end = 0;
      while (end < trimmed.size() && trimmed[end] != ' ' &&
             trimmed[end] != '\t' && trimmed[end] != '#') {
        ++end;
      }
      if (end > 0) {
        servers.emplace_back(trimmed.substr(0, end));
      }
    }
    return servers;
  }
};

class UniqueAddrInfo {
 public:
  UniqueAddrInfo() = default;
  explicit UniqueAddrInfo(addrinfo* head) : head_(head) {}
  ~UniqueAddrInfo() { reset(); }

  UniqueAddrInfo(const UniqueAddrInfo&) = delete;
  UniqueAddrInfo& operator=(const UniqueAddrInfo&) = delete;

  UniqueAddrInfo(UniqueAddrInfo&& other) noexcept : head_(other.head_) {
    other.head_ = nullptr;
  }
  UniqueAddrInfo& operator=(UniqueAddrInfo&& other) noexcept {
    if (this != &other) {
      reset();
      head_ = other.head_;
      other.head_ = nullptr;
    }
    return *this;
  }

  [[nodiscard]] addrinfo* get() const { return head_; }
  [[nodiscard]] explicit operator bool() const { return head_ != nullptr; }

  void reset() {
    if (head_ != nullptr) {
      freeaddrinfo(head_);
      head_ = nullptr;
    }
  }

 private:
  addrinfo* head_ = nullptr;
};

class Socket {
 public:
  Socket() = default;
  explicit Socket(int fd) : fd_(fd) {}
  ~Socket() { reset(); }

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  Socket(Socket&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  Socket& operator=(Socket&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  [[nodiscard]] int get() const { return fd_; }
  [[nodiscard]] explicit operator bool() const { return fd_ >= 0; }

  void reset() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
};

class SntpClient {
 public:
  [[nodiscard]] std::expected<Sample, std::string> query(
      std::string_view host) const {
    addrinfo hints{};
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = AF_UNSPEC;
    hints.ai_protocol = IPPROTO_UDP;

    addrinfo* raw = nullptr;
    const std::string port = std::to_string(kNtpPort);
    if (getaddrinfo(std::string(host).c_str(), port.c_str(), &hints, &raw) !=
            0 ||
        raw == nullptr) {
      return std::unexpected("resolve failed");
    }
    UniqueAddrInfo addrs(raw);

    std::optional<Sample> best;
    for (addrinfo* ai = addrs.get(); ai != nullptr; ai = ai->ai_next) {
      Socket sock{
          socket(ai->ai_family, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP)};
      if (!sock || connect(sock.get(), ai->ai_addr, ai->ai_addrlen) != 0) {
        continue;
      }
      if (auto sample = exchange_on(sock.get(), host)) {
        best = std::move(*sample);
        break;
      }
    }
    if (!best) {
      return std::unexpected("no reply");
    }
    return *best;
  }

 private:
  [[nodiscard]] static std::optional<Sample> exchange_on(
      int fd, std::string_view host) {
    for (int attempt = 0; attempt < kRetries; ++attempt) {
      timespec t1{};
      if (clock_gettime(CLOCK_REALTIME, &t1) != 0) {
        return std::nullopt;
      }
      const NtpPacket request =
          NtpPacket::client_request(NtpTimestamp::from_timespec(t1));
      if (send(fd, &request, sizeof(request), 0) !=
          static_cast<ssize_t>(sizeof(request))) {
        continue;
      }

      pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, kTimeoutMs) <= 0 || (pfd.revents & POLLIN) == 0) {
        continue;
      }

      NtpPacket reply{};
      const ssize_t got = recv(fd, &reply, sizeof(reply), 0);
      timespec t4{};
      clock_gettime(CLOCK_REALTIME, &t4);
      if (got < static_cast<ssize_t>(sizeof(reply)) ||
          !reply.is_usable_reply()) {
        continue;
      }

      const int64_t T1 = timespec_to_ns(t1);
      const int64_t T2 = reply.receive_stamp().to_unix_ns();
      const int64_t T3 = reply.transmit_stamp().to_unix_ns();
      const int64_t T4 = timespec_to_ns(t4);
      return Sample{.offset_ns = ((T2 - T1) + (T3 - T4)) / 2,
                    .delay_ns = (T4 - T1) - (T3 - T2),
                    .server = std::string(host)};
    }
    return std::nullopt;
  }
};

struct Options {
  bool query_only = false;
  bool stay = false;
  int retries = 1;
  std::vector<std::string> servers;

  [[nodiscard]] static std::expected<Options, int> parse(int argc,
                                                         char** argv) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg = argv[i];
      if (arg == "-h" || arg == "--help") {
        std::println(stderr,
                     "usage: ntpdate [-q|-s] [--retry N] [--stay] [server ...]");
        return std::unexpected(0);
      }
      if (arg == "-q") {
        opts.query_only = true;
        continue;
      }
      if (arg == "-s") {
        opts.query_only = false;
        continue;
      }
      if (arg == "--stay") {
        opts.stay = true;
        continue;
      }
      if (arg == "--retry") {
        if (i + 1 >= argc) {
          std::println(stderr, "ntpdate: --retry needs a count");
          return std::unexpected(1);
        }
        opts.retries = std::atoi(argv[++i]);
        if (opts.retries < 1) {
          opts.retries = 1;
        }
        continue;
      }
      if (arg.starts_with('-')) {
        std::println(stderr, "ntpdate: unknown option '{}'", arg);
        std::println(
            stderr,
            "usage: ntpdate [-q|-s] [--retry N] [--stay] [server ...]");
        return std::unexpected(1);
      }
      opts.servers.emplace_back(arg);
    }
    if (opts.servers.empty()) {
      opts.servers = NtpConfig::servers_from_file();
    }
    if (opts.servers.empty()) {
      opts.servers.emplace_back(kDefaultServer);
    }
    return opts;
  }
};

[[nodiscard]] bool step_realtime(int64_t offset_ns) {
  timespec now{};
  if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
    std::perror("ntpdate: clock_gettime");
    return false;
  }
  const timespec neu = ns_to_timespec(timespec_to_ns(now) + offset_ns);
  if (clock_settime(CLOCK_REALTIME, &neu) != 0) {
    std::perror("ntpdate: clock_settime");
    return false;
  }
  std::array<char, 64> buf{};
  time_t sec = neu.tv_sec;
  tm broken{};
  if (gmtime_r(&sec, &broken) != nullptr &&
      strftime(buf.data(), buf.size(), "%Y-%m-%d %H:%M:%S UTC", &broken) > 0) {
    std::println("ntpdate: set to {}", buf.data());
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  auto opts = Options::parse(argc, argv);
  if (!opts) {
    return opts.error();
  }

  const SntpClient client;
  std::optional<Sample> sample;
  // The local worker is ready; DNS and clock sync can take minutes offline.
  if (opts->stay) adastra_notify_ready();
  int rc = 1;
  for (int attempt = 0; attempt < opts->retries; ++attempt) {
    sample.reset();
    for (const auto& host : opts->servers) {
      auto result = client.query(host);
      if (result) {
        sample = std::move(*result);
        break;
      }
      std::println(stderr, "ntpdate: {}: {}", host, result.error());
    }
    if (sample) {
      std::println("ntpdate: {} offset {:+.6f}s delay {:.6f}s", sample->server,
                   static_cast<double>(sample->offset_ns) / 1e9,
                   static_cast<double>(sample->delay_ns) / 1e9);
      if (opts->query_only) {
        rc = 0;
      } else {
        rc = step_realtime(sample->offset_ns) ? 0 : 1;
      }
      break;
    }
    if (attempt + 1 < opts->retries) {
      sleep(2);
    }
  }
  if (opts->stay) {
    for (;;) {
      pause();
    }
  }
  return rc;
}
