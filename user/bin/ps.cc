/*
 * /bin/ps — list processes from /proc (C++).
 *
 * SysV-ish:  ps [-eAad] [-fjl] [-p pidlist] [-C name] [-o field,...]
 * BSD-ish:   ps [aux] [fjl]
 *
 * Available fields for -o: pid, ppid, uid, euid, ruid, user, ruser, stat,
 * state, comm, cmd, args, nlwp, threads. Unsupported fields (tty, %cpu, …)
 * print "-" / 0.
 */
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

enum class SelectMode {
  Self, /* default: calling process only */
  All,
  PidList,
  Comm,
};

enum class FormatMode {
  Default, /* PID STAT COMMAND */
  Full,    /* -f */
  Long,    /* -l */
  Jobs,    /* -j */
  User,    /* BSD u */
  Custom,  /* -o */
};

struct Proc {
  uint32_t pid = 0;
  uint32_t ppid = 0;
  uint32_t uid = 0;  /* real */
  uint32_t euid = 0; /* effective */
  uint32_t threads = 1;
  uint32_t tty_nr = 0;
  uint32_t pri = 0;
  int64_t ni = 0;
  uint64_t ticks = 0; /* utime + stime (100 Hz ticks) */
  char state = '?';
  std::string name;
};

struct Options {
  SelectMode select = SelectMode::Self;
  FormatMode format = FormatMode::Default;
  std::vector<uint32_t> pids;
  std::vector<std::string> comms;
  std::vector<std::string> fields; /* for Custom */
  bool header = true;
};

void usage() {
  std::println("usage: ps [options]");
  std::println("  -e, -A, a, x   all processes");
  std::println("  -a, -d         all with a tty (treated as all)");
  std::println("  -p PID,...     select by pid");
  std::println("  -C name,...    select by command name");
  std::println("  -f             full format");
  std::println("  -l             long format");
  std::println("  -j             jobs format");
  std::println("  -o field,...   custom columns");
  std::println("  u              user-oriented (BSD)");
  std::println(
      "  fields: pid ppid uid euid ruid user ruser stat state comm cmd args "
      "nlwp threads");
}

bool parse_u32(std::string_view s, uint32_t* out) {
  if (s.empty()) {
    return false;
  }
  uint32_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
    v = v * 10u + static_cast<uint32_t>(c - '0');
  }
  *out = v;
  return true;
}

/* Parse up to |max| whitespace-separated u32s from |s|; returns count. */
size_t parse_u32_list(std::string_view s, uint32_t* out, size_t max) {
  size_t n = 0;
  size_t i = 0;
  while (i < s.size() && n < max) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
      i++;
    }
    if (i >= s.size()) {
      break;
    }
    size_t j = i;
    while (j < s.size() && s[j] >= '0' && s[j] <= '9') {
      j++;
    }
    if (j == i) {
      break;
    }
    uint32_t v = 0;
    if (!parse_u32(s.substr(i, j - i), &v)) {
      break;
    }
    out[n++] = v;
    i = j;
  }
  return n;
}

std::string uid_name(uint32_t id) {
  /* One getpwuid per distinct uid, not per row: it rescans /etc/passwd
   * on every call, and most rows share a handful of uids. */
  static std::vector<std::pair<uint32_t, std::string>> cache;
  for (const auto& [cached_id, name] : cache) {
    if (cached_id == id) {
      return name;
    }
  }
  std::string name;
  if (struct passwd* pw = getpwuid(static_cast<uid_t>(id));
      pw != nullptr && pw->pw_name != nullptr && pw->pw_name[0] != '\0') {
    name = pw->pw_name;
  } else {
    name = std::format("{}", id);
  }
  cache.emplace_back(id, name);
  return name;
}

std::vector<std::string> split_list(std::string_view s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ',' || s[i] == ' ' || s[i] == '\t')) {
      i++;
    }
    if (i >= s.size()) {
      break;
    }
    size_t j = i;
    while (j < s.size() && s[j] != ',' && s[j] != ' ' && s[j] != '\t') {
      j++;
    }
    out.emplace_back(s.substr(i, j - i));
    i = j;
  }
  return out;
}

std::string read_file(const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return {};
  }
  std::string out;
  char buf[256];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      close(fd);
      return {};
    }
    if (n == 0) {
      break;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return out;
}

bool load_proc(uint32_t pid, Proc* out) {
  std::string path = std::format("/proc/{}/status", pid);
  std::string text = read_file(path);
  if (text.empty()) {
    return false;
  }
  out->pid = pid;
  out->ppid = 0;
  out->uid = 0;
  out->euid = 0;
  out->threads = 1;
  out->state = '?';
  out->name.clear();
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view line(text.data() + i, eol - i);
    auto colon = line.find(':');
    if (colon != std::string_view::npos) {
      std::string_view key = line.substr(0, colon);
      std::string_view val = line.substr(colon + 1);
      while (!val.empty() &&
             (val.front() == ' ' || val.front() == '\t')) {
        val.remove_prefix(1);
      }
      if (key == "Name") {
        out->name.assign(val);
      } else if (key == "State" && !val.empty()) {
        out->state = val.front();
      } else if (key == "Pid") {
        (void)parse_u32(val, &out->pid);
      } else if (key == "PPid") {
        (void)parse_u32(val, &out->ppid);
      } else if (key == "Uid") {
        uint32_t ids[4] = {};
        size_t n = parse_u32_list(val, ids, 4);
        if (n >= 1) {
          out->uid = ids[0];
        }
        if (n >= 2) {
          out->euid = ids[1];
        } else if (n >= 1) {
          out->euid = ids[0];
        }
      } else if (key == "Threads") {
        (void)parse_u32(val, &out->threads);
      }
    }
    i = eol + (eol < text.size() ? 1 : 0);
  }
  if (out->name.empty()) {
    out->name = "?";
  }

  /* /proc/PID/stat gives tty_nr, utime/stime, priority, and nice. */
  out->tty_nr = 0;
  out->pri = 0;
  out->ni = 0;
  out->ticks = 0;
  std::string stat_text = read_file(std::format("/proc/{}/stat", pid));
  size_t close_paren = stat_text.rfind(')');
  if (close_paren != std::string::npos) {
    std::string_view rest(stat_text.data() + close_paren + 1,
                          stat_text.size() - close_paren - 1);
    std::vector<std::string_view> f;
    size_t pos = 0;
    while (pos < rest.size()) {
      while (pos < rest.size() &&
             (rest[pos] == ' ' || rest[pos] == '\t' || rest[pos] == '\n')) {
        pos++;
      }
      size_t end = pos;
      while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t' &&
             rest[end] != '\n') {
        end++;
      }
      if (end > pos) {
        f.push_back(rest.substr(pos, end - pos));
      }
      pos = end;
    }
    /* f[4]=tty_nr, f[11]=utime, f[12]=stime, f[15]=priority, f[16]=nice */
    if (f.size() > 4) {
      (void)parse_u32(f[4], &out->tty_nr);
    }
    if (f.size() > 12) {
      uint32_t ut = 0;
      uint32_t st = 0;
      (void)parse_u32(f[11], &ut);
      (void)parse_u32(f[12], &st);
      out->ticks = static_cast<uint64_t>(ut) + static_cast<uint64_t>(st);
    }
    if (f.size() > 15) {
      (void)parse_u32(f[15], &out->pri);
    }
    if (f.size() > 16) {
      std::string_view ns = f[16];
      bool neg = !ns.empty() && ns.front() == '-';
      if (neg) {
        ns.remove_prefix(1);
      }
      uint32_t mag = 0;
      if (parse_u32(ns, &mag)) {
        out->ni = neg ? -static_cast<int64_t>(mag) : static_cast<int64_t>(mag);
      }
    }
  }
  return true;
}

std::vector<uint32_t> list_pids() {
  std::vector<uint32_t> pids;
  DIR* dir = opendir("/proc");
  if (dir == nullptr) {
    return pids;
  }
  for (;;) {
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    uint32_t pid = 0;
    if (parse_u32(dent->d_name, &pid)) {
      pids.push_back(pid);
    }
  }
  closedir(dir);
  std::sort(pids.begin(), pids.end());
  return pids;
}

bool apply_bsd_cluster(Options* opt, const char* cluster) {
  for (const char* p = cluster; *p != '\0'; p++) {
    switch (*p) {
      case 'a':
      case 'x':
        opt->select = SelectMode::All;
        break;
      case 'u':
        opt->format = FormatMode::User;
        break;
      case 'f':
        /* BSD forest — we lack PPID tree drawing; use full columns. */
        opt->format = FormatMode::Full;
        break;
      case 'j':
        opt->format = FormatMode::Jobs;
        break;
      case 'l':
        opt->format = FormatMode::Long;
        break;
      case 'w':
        /* wide: nothing to truncate today */
        break;
      case 'e':
        /* BSD e = show environment; ignore */
        break;
      default:
        return false;
    }
  }
  return true;
}

bool parse_args(int argc, char** argv, Options* opt) {
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (a[0] == '\0') {
      continue;
    }
    if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
      usage();
      return false;
    }
    if (a[0] != '-') {
      /* BSD cluster: aux, ax, … */
      if (!apply_bsd_cluster(opt, a)) {
        std::println("ps: error: unsupported option '{}'", a);
        usage();
        return false;
      }
      continue;
    }
    /* SysV: -ef, -e, -o pid,…, -p 1,2 */
    const char* p = a + 1;
    if (*p == '\0') {
      continue;
    }
    while (*p != '\0') {
      char c = *p++;
      switch (c) {
        case 'e':
        case 'A':
        case 'a':
        case 'd':
          opt->select = SelectMode::All;
          break;
        case 'f':
          opt->format = FormatMode::Full;
          break;
        case 'l':
          opt->format = FormatMode::Long;
          break;
        case 'j':
          opt->format = FormatMode::Jobs;
          break;
        case 'p': {
          const char* list = nullptr;
          if (*p != '\0') {
            list = p;
            p += std::strlen(p);
          } else if (i + 1 < argc) {
            list = argv[++i];
          } else {
            std::println("ps: -p requires a pid list");
            return false;
          }
          opt->select = SelectMode::PidList;
          for (const auto& s : split_list(list)) {
            uint32_t pid = 0;
            if (!parse_u32(s, &pid)) {
              std::println("ps: bad pid '{}'", s);
              return false;
            }
            opt->pids.push_back(pid);
          }
          break;
        }
        case 'C': {
          const char* list = nullptr;
          if (*p != '\0') {
            list = p;
            p += std::strlen(p);
          } else if (i + 1 < argc) {
            list = argv[++i];
          } else {
            std::println("ps: -C requires a command name");
            return false;
          }
          opt->select = SelectMode::Comm;
          for (auto& s : split_list(list)) {
            opt->comms.push_back(std::move(s));
          }
          break;
        }
        case 'o': {
          const char* list = nullptr;
          if (*p != '\0') {
            list = p;
            p += std::strlen(p);
          } else if (i + 1 < argc) {
            list = argv[++i];
          } else {
            std::println("ps: -o requires a format list");
            return false;
          }
          opt->format = FormatMode::Custom;
          opt->fields = split_list(list);
          if (opt->fields.empty()) {
            std::println("ps: empty -o format");
            return false;
          }
          break;
        }
        case '-':
          /* lone -- ignored */
          break;
        default:
          std::println("ps: error: unsupported option -- '{}'", c);
          usage();
          return false;
      }
    }
  }
  return true;
}

std::string field_value(const Proc& p, std::string_view key) {
  std::string k;
  k.reserve(key.size());
  for (char c : key) {
    k.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (k == "pid") {
    return std::format("{}", p.pid);
  }
  if (k == "ppid") {
    return std::format("{}", p.ppid);
  }
  if (k == "stat" || k == "state" || k == "s") {
    return std::format("{}", p.state);
  }
  if (k == "comm" || k == "cmd" || k == "command" || k == "args" ||
      k == "ucmd") {
    return p.name;
  }
  if (k == "nlwp" || k == "threads") {
    return std::format("{}", p.threads);
  }
  if (k == "uid" || k == "euid") {
    return std::format("{}", p.euid);
  }
  if (k == "ruid") {
    return std::format("{}", p.uid);
  }
  if (k == "user" || k == "euser") {
    return uid_name(p.euid);
  }
  if (k == "ruser") {
    return uid_name(p.uid);
  }
  if (k == "tty" || k == "tt") {
    if (p.tty_nr == 0) {
      return "?";
    }
    if (p.tty_nr == 1) {
      return "console";
    }
    return std::format("tty{}", p.tty_nr);
  }
  if (k == "time") {
    uint64_t secs = p.ticks / 100;
    uint64_t hours = secs / 3600;
    uint64_t mins = (secs / 60) % 60;
    uint64_t rem = secs % 60;
    return std::format("{:02}:{:02}:{:02}", hours, mins, rem);
  }
  if (k == "pri") {
    return std::format("{}", p.pri);
  }
  if (k == "ni") {
    return std::format("{}", p.ni);
  }
  if (k == "pcpu" || k == "%cpu" || k == "pmem" || k == "%mem" || k == "vsz" ||
      k == "rss" || k == "etime" || k == "sz") {
    return "0";
  }
  return "?";
}

const char* field_header(std::string_view key) {
  std::string k;
  for (char c : key) {
    k.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (k == "pid") {
    return "PID";
  }
  if (k == "ppid") {
    return "PPID";
  }
  if (k == "stat" || k == "state" || k == "s") {
    return "STAT";
  }
  if (k == "comm" || k == "ucmd") {
    return "COMMAND";
  }
  if (k == "cmd" || k == "command" || k == "args") {
    return "CMD";
  }
  if (k == "nlwp" || k == "threads") {
    return "NLWP";
  }
  if (k == "tty" || k == "tt") {
    return "TTY";
  }
  if (k == "user" || k == "ruser") {
    return "USER";
  }
  if (k == "uid" || k == "ruid") {
    return "UID";
  }
  if (k == "pcpu" || k == "%cpu") {
    return "%CPU";
  }
  if (k == "pmem" || k == "%mem") {
    return "%MEM";
  }
  if (k == "vsz") {
    return "VSZ";
  }
  if (k == "rss") {
    return "RSS";
  }
  if (k == "time") {
    return "TIME";
  }
  if (k == "etime") {
    return "ELAPSED";
  }
  if (k == "pri") {
    return "PRI";
  }
  if (k == "ni") {
    return "NI";
  }
  if (k == "sz") {
    return "SZ";
  }
  return "FIELD";
}

void set_default_fields(Options* opt) {
  if (opt->format == FormatMode::Custom) {
    return;
  }
  opt->fields.clear();
  switch (opt->format) {
    case FormatMode::Full:
      opt->fields = {"user", "pid", "ppid", "nlwp", "tty", "time", "cmd"};
      break;
    case FormatMode::Long:
      opt->fields = {"uid", "pid", "ppid", "pri", "ni", "sz", "stat", "tty",
                     "time", "cmd"};
      break;
    case FormatMode::Jobs:
      opt->fields = {"pid", "ppid", "nlwp", "tty", "time", "cmd"};
      break;
    case FormatMode::User:
      opt->fields = {"user", "pid", "%cpu", "%mem", "vsz", "rss", "tty", "stat",
                     "time", "command"};
      break;
    case FormatMode::Default:
    default:
      opt->fields = {"pid", "stat", "cmd"};
      break;
  }
}

void print_table(const Options& opt, const std::vector<Proc>& procs) {
  std::vector<size_t> widths(opt.fields.size(), 0);
  for (size_t i = 0; i < opt.fields.size(); i++) {
    widths[i] = std::strlen(field_header(opt.fields[i]));
  }
  std::vector<std::vector<std::string>> rows;
  rows.reserve(procs.size());
  for (const Proc& p : procs) {
    std::vector<std::string> row;
    row.reserve(opt.fields.size());
    for (size_t i = 0; i < opt.fields.size(); i++) {
      std::string v = field_value(p, opt.fields[i]);
      if (v.size() > widths[i]) {
        widths[i] = v.size();
      }
      row.push_back(std::move(v));
    }
    rows.push_back(std::move(row));
  }

  if (opt.header) {
    std::string line;
    for (size_t i = 0; i < opt.fields.size(); i++) {
      if (i > 0) {
        line.push_back(' ');
      }
      const char* h = field_header(opt.fields[i]);
      bool right = std::strcmp(h, "PID") == 0 || std::strcmp(h, "PPID") == 0 ||
                   std::strcmp(h, "NLWP") == 0 || std::strcmp(h, "UID") == 0 ||
                   std::strcmp(h, "VSZ") == 0 || std::strcmp(h, "RSS") == 0 ||
                   std::strcmp(h, "%CPU") == 0 || std::strcmp(h, "%MEM") == 0 ||
                   std::strcmp(h, "PRI") == 0 || std::strcmp(h, "NI") == 0 ||
                   std::strcmp(h, "SZ") == 0;
      if (right) {
        line += std::format("{:>{}}", h, widths[i]);
      } else {
        line += std::format("{:<{}}", h, widths[i]);
      }
    }
    std::println("{}", line);
  }

  for (const auto& row : rows) {
    std::string line;
    for (size_t i = 0; i < row.size(); i++) {
      if (i > 0) {
        line.push_back(' ');
      }
      const char* h = field_header(opt.fields[i]);
      bool right = std::strcmp(h, "PID") == 0 || std::strcmp(h, "PPID") == 0 ||
                   std::strcmp(h, "NLWP") == 0 || std::strcmp(h, "UID") == 0 ||
                   std::strcmp(h, "VSZ") == 0 || std::strcmp(h, "RSS") == 0 ||
                   std::strcmp(h, "%CPU") == 0 || std::strcmp(h, "%MEM") == 0 ||
                   std::strcmp(h, "PRI") == 0 || std::strcmp(h, "NI") == 0 ||
                   std::strcmp(h, "SZ") == 0;
      /* Last text column: no pad so long names print fully. */
      bool last_text = (i + 1 == row.size()) && !right;
      if (last_text) {
        line += row[i];
      } else if (right) {
        line += std::format("{:>{}}", row[i], widths[i]);
      } else {
        line += std::format("{:<{}}", row[i], widths[i]);
      }
    }
    std::println("{}", line);
  }
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse_args(argc, argv, &opt)) {
    return 1;
  }
  set_default_fields(&opt);

  std::vector<Proc> procs;
  if (opt.select == SelectMode::Self) {
    Proc p;
    if (load_proc(static_cast<uint32_t>(getpid()), &p)) {
      procs.push_back(std::move(p));
    }
  } else if (opt.select == SelectMode::PidList) {
    for (uint32_t pid : opt.pids) {
      Proc p;
      if (load_proc(pid, &p)) {
        procs.push_back(std::move(p));
      }
    }
  } else {
    for (uint32_t pid : list_pids()) {
      Proc p;
      if (!load_proc(pid, &p)) {
        continue;
      }
      if (opt.select == SelectMode::Comm) {
        bool match = false;
        for (const auto& c : opt.comms) {
          if (p.name == c) {
            match = true;
            break;
          }
        }
        if (!match) {
          continue;
        }
      }
      procs.push_back(std::move(p));
    }
  }

  print_table(opt, procs);
  return 0;
}
