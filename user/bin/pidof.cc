/*
 * /bin/pidof — print PIDs of running programs by name.
 *
 *   pidof [-s] [-q] [-o omitpid[,...]] name...
 *
 * Names match the /proc/PID/status Name field (comm). -s prints only the
 * first PID. -q is silent (exit status only). -o omits listed PIDs (use
 * %PPID for the caller's parent). Exit 0 if any match, 1 otherwise.
 */
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
  bool single = false;
  bool quiet = false;
  std::vector<uint32_t> omit;
  std::vector<std::string> names;
};

void usage() {
  std::println(stderr,
               "usage: pidof [-s] [-q] [-o omitpid[,...]] name...");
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

bool proc_name(uint32_t pid, std::string* name) {
  std::string text = read_file(std::format("/proc/{}/status", pid));
  if (text.empty()) {
    return false;
  }
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view line(text.data() + i, eol - i);
    constexpr std::string_view kName = "Name:";
    if (line.size() >= kName.size() && line.substr(0, kName.size()) == kName) {
      std::string_view val = line.substr(kName.size());
      while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
        val.remove_prefix(1);
      }
      name->assign(val);
      return !name->empty();
    }
    i = eol + (eol < text.size() ? 1 : 0);
  }
  return false;
}

bool omitted(const Options& opt, uint32_t pid) {
  for (uint32_t o : opt.omit) {
    if (o == pid) {
      return true;
    }
  }
  return false;
}

bool name_match(const Options& opt, const std::string& name) {
  for (const auto& n : opt.names) {
    if (name == n) {
      return true;
    }
  }
  return false;
}

bool parse_args(int argc, char** argv, Options* opt) {
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--help" || a == "-h") {
      usage();
      return false;
    }
    if (a == "-s") {
      opt->single = true;
      continue;
    }
    if (a == "-q") {
      opt->quiet = true;
      continue;
    }
    if (a == "-o" || a.starts_with("-o")) {
      std::string_view list;
      if (a.size() > 2) {
        list = a.substr(2);
      } else if (i + 1 < argc) {
        list = argv[++i];
      } else {
        std::println(stderr, "pidof: -o requires a pid list");
        return false;
      }
      for (const auto& s : split_list(list)) {
        if (s == "%PPID") {
          opt->omit.push_back(static_cast<uint32_t>(getppid()));
          continue;
        }
        uint32_t pid = 0;
        if (!parse_u32(s, &pid)) {
          std::println(stderr, "pidof: bad omit pid '{}'", s);
          return false;
        }
        opt->omit.push_back(pid);
      }
      continue;
    }
    if (a.starts_with("-")) {
      std::println(stderr, "pidof: unknown option '{}'", a);
      usage();
      return false;
    }
    opt->names.emplace_back(a);
  }
  if (opt->names.empty()) {
    usage();
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse_args(argc, argv, &opt)) {
    return 1;
  }

  DIR* dir = opendir("/proc");
  if (dir == nullptr) {
    std::perror("pidof: /proc");
    return 1;
  }

  std::vector<uint32_t> hits;
  for (;;) {
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    uint32_t pid = 0;
    if (!parse_u32(dent->d_name, &pid) || omitted(opt, pid)) {
      continue;
    }
    std::string name;
    if (!proc_name(pid, &name) || !name_match(opt, name)) {
      continue;
    }
    hits.push_back(pid);
    if (opt.single) {
      break;
    }
  }
  closedir(dir);

  if (hits.empty()) {
    return 1;
  }
  if (!opt.quiet) {
    for (size_t i = 0; i < hits.size(); i++) {
      if (i > 0) {
        std::fputc(' ', stdout);
      }
      std::print("{}", hits[i]);
    }
    std::fputc('\n', stdout);
  }
  return 0;
}
