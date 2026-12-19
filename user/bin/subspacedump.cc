/*
 * /bin/subspacedump — dump the latest message on a Subspace channel.
 *
 *   subspacedump [-C] [channel...]
 *
 * With no channel, list the live channels from /proc/subspace.
 * /subspace/ChannelDirectory and /subspace/Statistics are printed in a
 * human-readable table. Every other payload is dumped like "hexdump -C".
 * -C forces the hex dump even for those two channels.
 *
 * A leading slash is optional. A /proc/subspace name (dots for slashes) is
 * accepted. The dump joins as an unreliable subscriber so a reliable pipe
 * or socket is not blocked.
 */
#include "client.h"
#include "proto/subspace.phaser.h"

#include <dirent.h>
#include <unistd.h>

#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr auto kWait = std::chrono::milliseconds(3000);

void usage() {
  std::println(stderr, "usage: subspacedump [-C] [channel...]");
}

struct Options {
  bool force_hex = false;
  std::vector<std::string> channels;
};

std::optional<Options> parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      std::exit(0);
    }
    if (a == "-C") {
      o.force_hex = true;
      continue;
    }
    if (a.starts_with("-") && a != "-") {
      std::println(stderr, "subspacedump: invalid option -- {}", a);
      return std::nullopt;
    }
    o.channels.emplace_back(a);
  }
  return o;
}

/* /pipe/1 is listed as pipe.1; ChannelDirectory is subspace.ChannelDirectory. */
std::string canon_name(std::string_view in) {
  std::string s(in);
  constexpr std::string_view kProc = "/proc/subspace/";
  if (s.starts_with(kProc)) {
    s = s.substr(kProc.size());
  }
  if (!s.empty() && s[0] == '/') {
    return s;
  }
  if (s.find('/') == std::string::npos) {
    for (char& c : s) {
      if (c == '.') {
        c = '/';
      }
    }
  }
  if (s.empty() || s[0] != '/') {
    s.insert(s.begin(), '/');
  }
  return s;
}

std::string proc_name(std::string_view channel) {
  std::string out;
  size_t i = 0;
  while (i < channel.size() && channel[i] == '/') {
    i++;
  }
  for (; i < channel.size(); i++) {
    out.push_back(channel[i] == '/' ? '.' : channel[i]);
  }
  if (out.empty()) {
    out = channel;
  }
  return out;
}

bool channel_live(std::string_view channel) {
  const std::string path = std::format("/proc/subspace/{}", proc_name(channel));
  return ::access(path.c_str(), R_OK) == 0;
}

void hexdump_c(const void* data, size_t n) {
  const auto* p = static_cast<const unsigned char*>(data);
  std::string prev;
  bool have_prev = false;
  bool starred = false;
  for (size_t off = 0; off < n; off += 16) {
    const size_t row = n - off < 16 ? n - off : 16;
    std::string hex;
    std::string ascii;
    for (size_t i = 0; i < 16; i++) {
      if (i == 8) {
        hex.push_back(' ');
      }
      if (i < row) {
        const unsigned char c = p[off + i];
        hex += std::format(" {:02x}", c);
        ascii.push_back(std::isprint(c) ? static_cast<char>(c) : '.');
      } else {
        hex += "   ";
        ascii.push_back(' ');
      }
    }
    const std::string line = std::format("{:08x} {}  |{}|", off, hex, ascii);
    if (have_prev && hex == prev) {
      if (!starred) {
        std::println("*");
        starred = true;
      }
    } else {
      starred = false;
      std::println("{}", line);
      prev = hex;
      have_prev = true;
    }
  }
  std::println("{:08x}", n);
}

bool printable_type(std::string_view t) {
  for (unsigned char c : t) {
    if (c != '\t' && (c < 32 || c > 126)) {
      return false;
    }
  }
  return true;
}

void print_directory(const subspace::phaser::ChannelDirectory& dir) {
  std::println("server: {}", dir.server_id());
  std::println("{:<36} {:>5} {:>8} {:>4} {:>4} {:>8} {}", "name", "slots",
               "slot", "pubs", "subs", "reliable", "type");
  for (size_t i = 0; i < dir.channels_size(); i++) {
    const auto ch = dir.channels(i);
    const std::string name(ch.name());
    const std::string type(ch.type());
    std::string type_s;
    if (type.empty()) {
      type_s = "-";
    } else if (printable_type(type)) {
      type_s = type;
    } else {
      type_s = std::format("<{} bytes>", type.size());
    }
    std::println("{:<36} {:>5} {:>8} {:>4} {:>4} {:>8} {}", name, ch.num_slots(),
                 ch.slot_size(), ch.num_pubs(), ch.num_subs(),
                 ch.is_reliable() ? "yes" : "no", type_s);
  }
  std::println("{} channel{}", dir.channels_size(),
               dir.channels_size() == 1 ? "" : "s");
}

void print_statistics(const subspace::phaser::Statistics& st) {
  std::println("server: {}  machine: {}  sequence: {}  timestamp_ns: {}",
               st.server_id(), st.machine_name(), st.sequence(), st.timestamp());
  std::println("{:<36} {:>10} {:>10} {:>6} {:>8} {:>5} {:>8} {:>4} {:>4}",
               "name", "messages", "bytes", "drops", "max", "slots", "slot",
               "pubs", "subs");
  for (size_t i = 0; i < st.channels_size(); i++) {
    const auto ch = st.channels(i);
    const std::string name(ch.channel_name());
    std::println("{:<36} {:>10} {:>10} {:>6} {:>8} {:>5} {:>8} {:>4} {:>4}",
                 name, ch.total_messages(), ch.total_bytes(),
                 ch.total_drops(), ch.max_message_size(), ch.num_slots(),
                 ch.slot_size(), ch.num_pubs(), ch.num_subs());
  }
  std::println("{} channel{}", st.channels_size(),
               st.channels_size() == 1 ? "" : "s");
}

bool dump_known(std::string_view channel, const void* buf, size_t n) {
  const char* bytes = static_cast<const char*>(buf);
  if (channel == "/subspace/ChannelDirectory") {
    subspace::phaser::ChannelDirectory dir;
    if (!dir.ParseFromArray(bytes, n)) {
      return false;
    }
    print_directory(dir);
    return true;
  }
  if (channel == "/subspace/Statistics") {
    subspace::phaser::Statistics st;
    if (!st.ParseFromArray(bytes, n)) {
      return false;
    }
    print_statistics(st);
    return true;
  }
  return false;
}

int list_channels() {
  DIR* dir = ::opendir("/proc/subspace");
  if (dir == nullptr) {
    std::println(stderr, "subspacedump: cannot open /proc/subspace");
    return 1;
  }
  int n = 0;
  for (;;) {
    dirent* ent = ::readdir(dir);
    if (ent == nullptr) {
      break;
    }
    if (ent->d_name[0] == '.') {
      continue;
    }
    std::println("{}", canon_name(ent->d_name));
    n++;
  }
  ::closedir(dir);
  if (n == 0) {
    std::println(stderr, "subspacedump: no live channels");
    return 1;
  }
  return 0;
}

int dump_one(subspace::Client& client, std::string_view raw, bool force_hex) {
  const std::string channel = canon_name(raw);
  if (!channel_live(channel)) {
    std::println(stderr, "subspacedump: {}: no such channel", channel);
    return 1;
  }

  subspace::SubscriberOptions opts;
  opts.SetReliable(false);
  auto sub_or = client.CreateSubscriber(channel, opts);
  if (!sub_or) {
    std::println(stderr, "subspacedump: {}: {}", channel,
                 sub_or.status().message());
    return 1;
  }
  subspace::Subscriber sub = std::move(*sub_or);

  auto msg_or = sub.ReadMessage();
  if (!msg_or) {
    std::println(stderr, "subspacedump: {}: {}", channel,
                 msg_or.status().message());
    return 1;
  }
  subspace::Message msg = std::move(*msg_or);
  if (msg.length == 0 && msg.buffer == nullptr) {
    /* Discovery channels republish on subscribe; others may be idle. */
    if (auto st = sub.Wait(kWait); !st) {
      std::println(stderr, "subspacedump: {}: no message ({})", channel,
                   st.message());
      return 1;
    }
    msg_or = sub.ReadMessage();
    if (!msg_or) {
      std::println(stderr, "subspacedump: {}: {}", channel,
                   msg_or.status().message());
      return 1;
    }
    msg = std::move(*msg_or);
  }
  if (msg.length > 0 && msg.buffer == nullptr) {
    std::println(stderr, "subspacedump: {}: empty payload pointer", channel);
    return 1;
  }

  std::println("== {}  ordinal {}  {} bytes ==", channel, msg.ordinal,
               msg.length);
  const bool known = !force_hex && dump_known(channel, msg.buffer, msg.length);
  if (!known) {
    hexdump_c(msg.buffer, msg.length);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  auto opt = parse(argc, argv);
  if (!opt) {
    usage();
    return 1;
  }
  if (opt->channels.empty()) {
    return list_channels();
  }

  auto client_or = subspace::Client::Create("subspacedump");
  if (!client_or) {
    std::println(stderr, "subspacedump: init failed: {}",
                 client_or.status().message());
    return 1;
  }

  int status = 0;
  for (const std::string& name : opt->channels) {
    if (dump_one(*client_or->get(), name, opt->force_hex) != 0) {
      status = 1;
    }
  }
  return status;
}
