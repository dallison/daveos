/*
 * /bin/kill — send a signal to processes.
 *
 *   kill [-s sig | -sig] pid...
 *   kill -l [sig...]
 *
 * Default signal is TERM. Names may omit the SIG prefix (TERM, KILL, HUP, …).
 */
#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct SigName {
  int num;
  const char* name; /* without SIG */
};

/* Linux/DaveOS numbers from <signal.h>. */
constexpr SigName k_sigs[] = {
    {SIGHUP, "HUP"},   {SIGINT, "INT"},   {SIGQUIT, "QUIT"},
    {SIGILL, "ILL"},   {SIGTRAP, "TRAP"}, {SIGABRT, "ABRT"},
    {SIGBUS, "BUS"},   {SIGFPE, "FPE"},   {SIGKILL, "KILL"},
    {SIGUSR1, "USR1"}, {SIGSEGV, "SEGV"}, {SIGUSR2, "USR2"},
    {SIGPIPE, "PIPE"}, {SIGALRM, "ALRM"}, {SIGTERM, "TERM"},
    {SIGCHLD, "CHLD"}, {SIGCONT, "CONT"}, {SIGSTOP, "STOP"},
    {SIGTSTP, "TSTP"}, {SIGTTIN, "TTIN"}, {SIGTTOU, "TTOU"},
};

void usage() {
  std::println(stderr, "usage: kill [-s sig|-sig] pid...");
  std::println(stderr, "       kill -l [sig...]");
}

bool parse_int(std::string_view s, long* out) {
  if (s.empty()) {
    return false;
  }
  bool neg = false;
  size_t i = 0;
  if (s[0] == '-') {
    neg = true;
    i = 1;
    if (i >= s.size()) {
      return false;
    }
  }
  long v = 0;
  for (; i < s.size(); i++) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
    v = v * 10 + (s[i] - '0');
  }
  *out = neg ? -v : v;
  return true;
}

std::string upper(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

const char* name_for(int sig) {
  for (const SigName& e : k_sigs) {
    if (e.num == sig) {
      return e.name;
    }
  }
  return nullptr;
}

bool parse_signal(std::string_view arg, int* out) {
  if (arg.empty()) {
    return false;
  }
  long n = 0;
  if (parse_int(arg, &n)) {
    if (n < 0 || n >= 32) {
      return false;
    }
    *out = static_cast<int>(n);
    return true;
  }
  std::string name = upper(arg);
  if (name.starts_with("SIG") && name.size() > 3) {
    name = name.substr(3);
  }
  for (const SigName& e : k_sigs) {
    if (name == e.name) {
      *out = e.num;
      return true;
    }
  }
  return false;
}

void list_all() {
  int col = 0;
  for (const SigName& e : k_sigs) {
    std::printf("%2d) SIG%-6s", e.num, e.name);
    col++;
    if (col == 5) {
      std::printf("\n");
      col = 0;
    } else {
      std::printf("  ");
    }
  }
  if (col != 0) {
    std::printf("\n");
  }
}

int list_one(std::string_view arg) {
  int sig = 0;
  if (!parse_signal(arg, &sig)) {
    std::println(stderr, "kill: invalid signal '{}'", arg);
    return 1;
  }
  if (const char* name = name_for(sig); name != nullptr) {
    /* Numeric arg → name; name arg → number (usual kill -l behavior). */
    long n = 0;
    if (parse_int(arg, &n)) {
      std::println("{}", name);
    } else {
      std::println("{}", sig);
    }
  } else {
    std::println("{}", sig);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int sig = SIGTERM;
  bool list = false;
  std::vector<char*> pids;
  std::vector<char*> list_args;

  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        pids.push_back(argv[j]);
      }
      break;
    }
    if (a == "-l" || a == "-L") {
      list = true;
      continue;
    }
    if (a == "-s" || a == "--signal") {
      if (i + 1 >= argc) {
        usage();
        return 1;
      }
      if (!parse_signal(argv[++i], &sig)) {
        std::println(stderr, "kill: invalid signal '{}'", argv[i]);
        return 1;
      }
      continue;
    }
    if (a.size() >= 2 && a[0] == '-') {
      /* -9, -KILL, -SIGTERM */
      if (parse_signal(a.substr(1), &sig)) {
        continue;
      }
      /* Fall through: might be a negative pid (unsupported). */
    }
    if (list) {
      list_args.push_back(argv[i]);
    } else {
      pids.push_back(argv[i]);
    }
  }

  if (list) {
    if (list_args.empty()) {
      list_all();
      return 0;
    }
    int rc = 0;
    for (char* a : list_args) {
      if (list_one(a) != 0) {
        rc = 1;
      }
    }
    return rc;
  }

  if (pids.empty()) {
    usage();
    return 1;
  }

  int rc = 0;
  for (char* p : pids) {
    long pid = 0;
    if (!parse_int(p, &pid) || pid <= 0) {
      std::println(stderr, "kill: invalid pid '{}'", p);
      rc = 1;
      continue;
    }
    if (::kill(static_cast<pid_t>(pid), sig) != 0) {
      std::string msg = std::format("kill: ({})", pid);
      std::perror(msg.c_str());
      rc = 1;
    }
  }
  return rc;
}
