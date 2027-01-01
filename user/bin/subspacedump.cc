/*
 * /bin/subspacedump — dump the messages currently in a Subspace channel.
 *
 *   subspacedump [-C] [-f] [-n N] [channel...]
 *   subspacedump --complete [cmd] [cur] [prev]
 *
 * With no channel, list the live channels from /proc/subspace.
 * /subspace/ChannelDirectory and /subspace/Statistics are printed in a
 * human-readable table. Every other payload is dumped like "hexdump -C".
 * -C forces the hex dump even for those two channels.
 * -n N prints only the N newest messages still in the ring.
 * -f keeps the subscriber open and prints each new message as it arrives.
 *
 * A leading slash is optional. A /proc/subspace name (dots for slashes) is
 * accepted. The dump joins as an unreliable subscriber so a reliable pipe
 * or socket is not blocked. Registration seeds the messages currently in
 * the channel, and kReadNext walks them so the dump can print every one.
 */
#include "client.h"
#include "proto/subspace_telemetry.phaser.h"

#include <dirent.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

void usage() {
  std::println(stderr, "usage: subspacedump [-C] [-f] [-n N] [channel...]");
}

struct Options {
  bool force_hex = false;
  bool follow = false;
  std::optional<int> newest;
  std::vector<std::string> channels;
};

bool parse_newest(std::string_view text, int* out) {
  if (text.empty() || out == nullptr) {
    return false;
  }
  int n = 0;
  for (char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    const int digit = c - '0';
    if (n > (2147483647 - digit) / 10) {
      return false;
    }
    n = n * 10 + digit;
  }
  if (n < 1) {
    return false;
  }
  *out = n;
  return true;
}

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
    if (a == "-f" || a == "--follow") {
      o.follow = true;
      continue;
    }
    if (a == "-n" || a == "--newest") {
      if (i + 1 >= argc) {
        std::println(stderr, "subspacedump: {} requires a count", a);
        return std::nullopt;
      }
      int n = 0;
      if (!parse_newest(argv[++i], &n)) {
        std::println(stderr, "subspacedump: invalid count -- {}", argv[i]);
        return std::nullopt;
      }
      o.newest = n;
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

/* Type is shown only when it is a short printable string. Anything binary
 * or longer than this is listed as "binary data". */
constexpr size_t kMaxReadableType = 32;

bool readable_type(std::string_view t) {
  if (t.empty() || t.size() > kMaxReadableType) {
    return false;
  }
  for (unsigned char c : t) {
    if (c < 32 || c > 126) {
      return false;
    }
  }
  return true;
}

void print_directory(const subspace::telemetry::phaser::ChannelDirectory& dir) {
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
    } else if (readable_type(type)) {
      type_s = type;
    } else {
      type_s = "binary data";
    }
    std::println("{:<36} {:>5} {:>8} {:>4} {:>4} {:>8} {}", name, ch.num_slots(),
                 ch.slot_size(), ch.num_pubs(), ch.num_subs(),
                 ch.is_reliable() ? "yes" : "no", type_s);
  }
  std::println("{} channel{}", dir.channels_size(),
               dir.channels_size() == 1 ? "" : "s");
}

void print_statistics(const subspace::telemetry::phaser::Statistics& st) {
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
    subspace::telemetry::phaser::ChannelDirectory dir;
    if (!dir.ParseFromArray(bytes, n)) {
      return false;
    }
    print_directory(dir);
    return true;
  }
  if (channel == "/subspace/Statistics") {
    subspace::telemetry::phaser::Statistics st;
    if (!st.ParseFromArray(bytes, n)) {
      return false;
    }
    print_statistics(st);
    return true;
  }
  return false;
}

bool starts_with_prefix(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

void add_complete(std::vector<std::string>& out, std::string name,
                  std::string_view prefix) {
  if (!prefix.empty() && !starts_with_prefix(name, prefix)) {
    return;
  }
  for (const std::string& e : out) {
    if (e == name) {
      return;
    }
  }
  out.push_back(std::move(name));
}

int complete_words(std::string_view cur, std::string_view prev) {
  if (prev == "-n" || prev == "--newest") {
    return 0;
  }
  std::vector<std::string> out;
  if (!cur.empty() && cur[0] == '-') {
    constexpr std::string_view kOpts[] = {"-C", "-f", "--follow", "-n",
                                          "--newest", "-h", "--help"};
    for (std::string_view opt : kOpts) {
      add_complete(out, std::string(opt), cur);
    }
  } else {
    DIR* dir = ::opendir("/proc/subspace");
    if (dir == nullptr) {
      return 1;
    }
    for (;;) {
      dirent* ent = ::readdir(dir);
      if (ent == nullptr) {
        break;
      }
      if (ent->d_name[0] == '.') {
        continue;
      }
      const std::string dotted = ent->d_name;
      const std::string slash = canon_name(dotted);
      const std::string proc = std::format("/proc/subspace/{}", dotted);
      if (starts_with_prefix(cur, "/proc")) {
        add_complete(out, proc, cur);
        continue;
      }
      const bool dotted_style =
          !cur.empty() && cur.find('/') == std::string_view::npos &&
          cur.find('.') != std::string_view::npos;
      if (dotted_style) {
        add_complete(out, dotted, cur);
        continue;
      }
      add_complete(out, slash, cur);
      if (!cur.empty() && cur[0] != '/') {
        std::string bare = slash;
        if (!bare.empty() && bare[0] == '/') {
          bare.erase(bare.begin());
        }
        if (starts_with_prefix(bare, cur) || starts_with_prefix(dotted, cur)) {
          add_complete(out, slash, {});
        }
      }
    }
    ::closedir(dir);
  }
  std::sort(out.begin(), out.end());
  for (const std::string& name : out) {
    std::println("{}", name);
  }
  return 0;
}

int complete_main(int argc, char** argv) {
  std::string_view cur;
  std::string_view prev;
  if (argc >= 5) {
    cur = argv[3] != nullptr ? argv[3] : "";
    prev = argv[4] != nullptr ? argv[4] : "";
  } else if (argc >= 4) {
    cur = argv[2] != nullptr ? argv[2] : "";
    prev = argv[3] != nullptr ? argv[3] : "";
  }
  return complete_words(cur, prev);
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

struct DumpedMessage {
  uint64_t ordinal = 0;
  uint64_t timestamp = 0;
  std::string payload;
};

void print_message(std::string_view channel, const DumpedMessage& msg,
                   size_t index, size_t count, bool force_hex, bool follow) {
  if (follow) {
    std::println("== {}  message {}  ordinal {}  timestamp {}  {} bytes ==",
                 channel, index, msg.ordinal, msg.timestamp,
                 msg.payload.size());
  } else {
    std::println("== {}  message {}/{}  ordinal {}  timestamp {}  {} bytes ==",
                 channel, index, count, msg.ordinal, msg.timestamp,
                 msg.payload.size());
  }
  const void* bytes = msg.payload.empty() ? nullptr : msg.payload.data();
  const bool known =
      !force_hex && dump_known(channel, bytes, msg.payload.size());
  if (!known) {
    hexdump_c(bytes, msg.payload.size());
  }
  if (follow) {
    std::fflush(stdout);
  }
}

bool read_available(subspace::Subscriber& sub, std::string_view channel,
                    std::vector<DumpedMessage>* out) {
  for (;;) {
    auto msg_or = sub.ReadMessage();
    if (!msg_or) {
      std::println(stderr, "subspacedump: {}: {}", channel,
                   msg_or.status().message());
      return false;
    }
    subspace::Message msg = std::move(*msg_or);
    if (msg.length == 0 && msg.buffer == nullptr) {
      return true;
    }
    if (msg.length > 0 && msg.buffer == nullptr) {
      std::println(stderr, "subspacedump: {}: empty payload pointer", channel);
      return false;
    }
    DumpedMessage dumped;
    dumped.ordinal = msg.ordinal;
    dumped.timestamp = msg.timestamp;
    dumped.payload.assign(static_cast<const char*>(msg.buffer), msg.length);
    out->push_back(std::move(dumped));
  }
}

struct OpenDump {
  std::string channel;
  subspace::Subscriber sub;
  size_t printed = 0;
};

int print_batch(OpenDump& dump, std::vector<DumpedMessage>& messages,
                bool force_hex, std::optional<int> newest, bool follow,
                bool initial) {
  if (initial && newest.has_value() &&
      messages.size() > static_cast<size_t>(*newest)) {
    messages.erase(messages.begin(),
                   messages.end() - static_cast<std::ptrdiff_t>(*newest));
  }
  if (initial && messages.empty() && !follow) {
    std::println("== {}  0 messages ==", dump.channel);
    hexdump_c(nullptr, 0);
    return 0;
  }
  const size_t count = messages.size();
  for (size_t i = 0; i < messages.size(); i++) {
    dump.printed++;
    print_message(dump.channel, messages[i], follow ? dump.printed : i + 1,
                  count, force_hex, follow);
  }
  return 0;
}

bool open_dump(subspace::Client& client, std::string_view raw, OpenDump* out) {
  const std::string channel = canon_name(raw);
  if (!channel_live(channel)) {
    std::println(stderr, "subspacedump: {}: no such channel", channel);
    return false;
  }
  subspace::SubscriberOptions opts;
  opts.SetReliable(false);
  auto sub_or = client.CreateSubscriber(channel, opts);
  if (!sub_or) {
    std::println(stderr, "subspacedump: {}: {}", channel,
                 sub_or.status().message());
    return false;
  }
  out->channel = channel;
  out->sub = std::move(*sub_or);
  out->printed = 0;
  return true;
}

int dump_one(subspace::Client& client, std::string_view raw, bool force_hex,
             std::optional<int> newest) {
  OpenDump dump;
  if (!open_dump(client, raw, &dump)) {
    return 1;
  }
  std::vector<DumpedMessage> messages;
  if (!read_available(dump.sub, dump.channel, &messages)) {
    return 1;
  }
  return print_batch(dump, messages, force_hex, newest, false, true);
}

int follow_channels(subspace::Client& client,
                    const std::vector<std::string>& names, bool force_hex,
                    std::optional<int> newest) {
  std::vector<OpenDump> dumps;
  dumps.reserve(names.size());
  int status = 0;
  for (const std::string& name : names) {
    OpenDump dump;
    if (!open_dump(client, name, &dump)) {
      status = 1;
      continue;
    }
    dumps.push_back(std::move(dump));
  }
  if (dumps.empty()) {
    return 1;
  }

  for (OpenDump& dump : dumps) {
    std::vector<DumpedMessage> messages;
    if (!read_available(dump.sub, dump.channel, &messages)) {
      return 1;
    }
    if (print_batch(dump, messages, force_hex, newest, true, true) != 0) {
      return 1;
    }
  }

  std::print(stderr, "subspacedump: following");
  for (const OpenDump& dump : dumps) {
    std::print(stderr, " {}", dump.channel);
  }
  std::println(stderr, "");
  std::fflush(stderr);

  std::vector<pollfd> pfds(dumps.size());
  for (;;) {
    for (size_t i = 0; i < dumps.size(); i++) {
      pfds[i] = dumps[i].sub.GetPollFd();
    }
    const int n = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), -1);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      std::println(stderr, "subspacedump: poll failed");
      return 1;
    }
    for (size_t i = 0; i < dumps.size(); i++) {
      if ((pfds[i].revents & (POLLIN | POLLERR | POLLHUP)) == 0) {
        continue;
      }
      std::vector<DumpedMessage> messages;
      if (!read_available(dumps[i].sub, dumps[i].channel, &messages)) {
        return 1;
      }
      if (print_batch(dumps[i], messages, force_hex, std::nullopt, true,
                      false) != 0) {
        return 1;
      }
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && argv[1] != nullptr &&
      std::string_view(argv[1]) == "--complete") {
    return complete_main(argc, argv);
  }
  if (std::getenv("COMP_LINE") != nullptr && argc >= 2 && argv[1] != nullptr &&
      argv[1][0] != '-') {
    return complete_words(argc >= 3 && argv[2] != nullptr ? argv[2] : "",
                          argc >= 4 && argv[3] != nullptr ? argv[3] : "");
  }
  auto opt = parse(argc, argv);
  if (!opt) {
    usage();
    return 1;
  }
  if (opt->channels.empty()) {
    if (opt->follow) {
      std::println(stderr, "subspacedump: -f requires a channel");
      usage();
      return 1;
    }
    return list_channels();
  }

  auto client_or = subspace::Client::Create("subspacedump");
  if (!client_or) {
    std::println(stderr, "subspacedump: init failed: {}",
                 client_or.status().message());
    return 1;
  }

  if (opt->follow) {
    return follow_channels(*client_or->get(), opt->channels, opt->force_hex,
                           opt->newest);
  }

  int status = 0;
  for (const std::string& name : opt->channels) {
    if (dump_one(*client_or->get(), name, opt->force_hex, opt->newest) != 0) {
      status = 1;
    }
  }
  return status;
}
