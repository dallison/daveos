/*
 * bootstrapd — early supervisor, intended to run as pid 1.
 *
 * Statically linked (see //user/bin:bootstrapd) so it needs neither the
 * dynamic loader nor libc shared objects from the root filesystem. As
 * pid 1 it puts the console on stdio, creates the runtime directories,
 * and supervises one essential service: /sbin/init, which keeps its
 * existing startup role (mounts, AdAstra). bootstrapd adds what init
 * cannot do for itself: reaping every orphan adopted by pid 1, and
 * restarting init (with AdAstra) if it dies, within a restart limit.
 *
 * Additional essential services can be declared in
 * /etc/bootstrapd.conf (or with --service) and are supervised
 * independently of AdAstra; AdAstra keeps supervising everything else.
 * A service that exhausts its restart limit stays down (state=failed)
 * until the recovery console revives it.
 *
 * Recovery console (off by default as pid 1, because getty owns the
 * console; on when run by hand): commands on stdin —
 *   status | restart NAME | stop NAME | start NAME | help
 * EOF on stdin disables the console but does not stop supervision.
 *
 *   bootstrapd [--config=PATH] [--service name,path[,args...]]
 *              [--restart-limit=N] [--restart-window=SEC]
 *              [--recovery-console]
 *
 * Config file lines (whitespace separated, # comments):
 *   service NAME PATH [ARGS...]
 *   restart-limit N | restart-window SEC | recovery-console
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace {

struct Service {
  std::string name;
  std::string path;
  std::vector<std::string> args;
  pid_t pid = -1;
  int restarts = 0;
  uint64_t window_start_us = 0;
  uint64_t next_start_us = 0;
  bool stopped = false;
  bool failed = false;
  bool manual_restart = false;
};

uint64_t now_us() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000 +
         static_cast<uint64_t>(ts.tv_nsec) / 1000;
}

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stdout, "bootstrapd: ");
  vfprintf(stdout, fmt, ap);
  va_end(ap);
  fputc('\n', stdout);
  fflush(stdout);
}

std::vector<Service> g_services;
int g_restart_limit = 5;
uint64_t g_restart_window_us = 60ull * 1000000;
bool g_recovery_console = false;

void console_stdio() {
  int fd = open("/dev/console", O_RDWR);
  if (fd < 0) {
    return;
  }
  (void)dup2(fd, STDIN_FILENO);
  (void)dup2(fd, STDOUT_FILENO);
  (void)dup2(fd, STDERR_FILENO);
  if (fd > STDERR_FILENO) {
    close(fd);
  }
}

Service* find_service(const std::string& name) {
  for (Service& s : g_services) {
    if (s.name == name) {
      return &s;
    }
  }
  return nullptr;
}

void add_service(std::string name, std::string path,
                 std::vector<std::string> args) {
  if (name.empty() || path.empty() || find_service(name) != nullptr) {
    logf("ignoring bad or duplicate service %s %s", name.c_str(),
         path.c_str());
    return;
  }
  Service s;
  s.name = std::move(name);
  s.path = std::move(path);
  s.args = std::move(args);
  g_services.push_back(std::move(s));
}

void print_status() {
  for (const Service& s : g_services) {
    const char* state = s.failed ? "failed"
                        : s.stopped ? "stopped"
                        : s.pid > 0 ? "running"
                                    : "backing-off";
    logf("service %s state=%s pid=%d restarts=%d", s.name.c_str(), state,
         static_cast<int>(s.pid), s.restarts);
  }
}

void revive(Service& s) {
  s.stopped = false;
  s.failed = false;
  s.restarts = 0;
  s.window_start_us = now_us();
  s.next_start_us = now_us();
}

void handle_command(const std::string& line) {
  std::vector<std::string> tok;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() &&
           (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
      i++;
    }
    size_t j = i;
    while (j < line.size() && line[j] != ' ' && line[j] != '\t' &&
           line[j] != '\r') {
      j++;
    }
    if (j > i) {
      tok.push_back(line.substr(i, j - i));
    }
    i = j;
  }
  if (tok.empty() || tok[0].empty() || tok[0][0] == '#') {
    return;
  }
  if (tok[0] == "status") {
    print_status();
    return;
  }
  if (tok[0] == "help") {
    logf("commands: status | restart NAME | stop NAME | start NAME | help");
    return;
  }
  if (tok.size() != 2 ||
      (tok[0] != "restart" && tok[0] != "stop" && tok[0] != "start")) {
    logf("unknown command: %s", line.c_str());
    return;
  }
  Service* s = find_service(tok[1]);
  if (s == nullptr) {
    logf("%s: no such service", tok[0].c_str());
    return;
  }
  if (tok[0] == "stop") {
    s->stopped = true;
    s->manual_restart = false;
    if (s->pid > 0) {
      kill(s->pid, SIGTERM);
    }
    logf("%s stopped", s->name.c_str());
    return;
  }
  if (tok[0] == "start") {
    revive(*s);
    logf("%s starting", s->name.c_str());
    return;
  }
  /* restart */
  revive(*s);
  if (s->pid > 0) {
    s->manual_restart = true; /* reap will relaunch at once, off-limit */
    kill(s->pid, SIGTERM);
  }
  logf("%s restarting", s->name.c_str());
}

void read_config(const char* path) {
  FILE* f = fopen(path, "r");
  if (f == nullptr) {
    return;
  }
  char buf[1024];
  while (fgets(buf, sizeof(buf), f) != nullptr) {
    std::string line(buf);
    size_t hash = line.find('#');
    if (hash != std::string::npos) {
      line.resize(hash);
    }
    std::vector<std::string> tok;
    size_t i = 0;
    while (i < line.size()) {
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t' ||
                                 line[i] == '\r' || line[i] == '\n')) {
        i++;
      }
      size_t j = i;
      while (j < line.size() && line[j] != ' ' && line[j] != '\t' &&
             line[j] != '\r' && line[j] != '\n') {
        j++;
      }
      if (j > i) {
        tok.push_back(line.substr(i, j - i));
      }
      i = j;
    }
    if (tok.empty()) {
      continue;
    }
    if (tok[0] == "service" && tok.size() >= 3) {
      add_service(tok[1], tok[2],
                  std::vector<std::string>(tok.begin() + 3, tok.end()));
    } else if (tok[0] == "restart-limit" && tok.size() >= 2) {
      g_restart_limit = atoi(tok[1].c_str());
    } else if (tok[0] == "restart-window" && tok.size() >= 2) {
      g_restart_window_us =
          static_cast<uint64_t>(atoi(tok[1].c_str())) * 1000000;
    } else if (tok[0] == "recovery-console") {
      g_recovery_console = true;
    } else {
      logf("ignoring config line: %s", tok[0].c_str());
    }
  }
  fclose(f);
  logf("read config %s", path);
}

void add_cli_service(const char* spec) {
  std::vector<std::string> parts;
  const char* p = spec;
  while (*p != '\0') {
    const char* comma = strchr(p, ',');
    size_t n = comma != nullptr ? static_cast<size_t>(comma - p)
                                : strlen(p);
    if (n > 0) {
      parts.emplace_back(p, n);
    }
    if (comma == nullptr) {
      break;
    }
    p = comma + 1;
  }
  if (parts.size() < 2) {
    logf("ignoring bad --service %s (want name,path[,args...])", spec);
    return;
  }
  add_service(parts[0], parts[1],
              std::vector<std::string>(parts.begin() + 2, parts.end()));
}

void start_service(Service& s) {
  pid_t pid = fork();
  if (pid < 0) {
    logf("%s: fork failed", s.name.c_str());
    s.next_start_us = now_us() + 1000000;
    return;
  }
  if (pid == 0) {
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(s.path.c_str()));
    for (const std::string& a : s.args) {
      argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    execv(s.path.c_str(), argv.data());
    fprintf(stderr, "bootstrapd: exec %s failed: %s\n", s.path.c_str(),
            strerror(errno));
    _exit(127);
  }
  s.pid = pid;
  logf("%s started pid=%d", s.name.c_str(), static_cast<int>(pid));
}

void note_exit(Service& s, int status) {
  logf("%s exited pid=%d status=%d", s.name.c_str(), static_cast<int>(s.pid),
       status);
  s.pid = -1;
  const uint64_t now = now_us();
  if (s.stopped) {
    return;
  }
  if (s.manual_restart) {
    s.manual_restart = false;
    s.next_start_us = now;
    return;
  }
  if (s.window_start_us == 0 || now - s.window_start_us > g_restart_window_us) {
    s.restarts = 0;
    s.window_start_us = now;
  }
  if (s.restarts >= g_restart_limit) {
    s.failed = true;
    logf("%s restart limit (%d in %llus) reached; staying failed until "
         "recovery console revives it",
         s.name.c_str(), g_restart_limit,
         static_cast<unsigned long long>(g_restart_window_us / 1000000));
    return;
  }
  s.restarts++;
  int shift = s.restarts - 1;
  if (shift > 4) {
    shift = 4;
  }
  uint64_t backoff_us = 250000ull << shift;
  if (backoff_us > 4000000) {
    backoff_us = 4000000;
  }
  s.next_start_us = now + backoff_us;
}

void reap_all() {
  for (;;) {
    int status = 0;
    pid_t pid = waitpid(-1, &status, WNOHANG);
    if (pid <= 0) {
      return;
    }
    bool matched = false;
    for (Service& s : g_services) {
      if (s.pid == pid) {
        note_exit(s, status);
        matched = true;
        break;
      }
    }
    if (!matched) {
      /* A pid 1 supervisor inherits orphans; nobody else is left to reap
       * them, and a zombie pid 1 child is forever otherwise. */
      logf("reaped orphan pid=%d status=%d", static_cast<int>(pid), status);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGQUIT, SIG_IGN);
  (void)signal(SIGTSTP, SIG_IGN);
  (void)signal(SIGPIPE, SIG_IGN);

  const bool is_pid1 = getpid() == 1;
  const char* config_path = "/etc/bootstrapd.conf";
  bool limit_from_cli = false;
  bool window_from_cli = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0) {
      printf("usage: bootstrapd [--config=PATH] "
             "[--service name,path[,args...]] [--restart-limit=N] "
             "[--restart-window=SEC] [--recovery-console]\n");
      return 0;
    } else if (strncmp(argv[i], "--config=", 9) == 0) {
      config_path = argv[i] + 9;
    } else if (strncmp(argv[i], "--service=", 10) == 0) {
      add_cli_service(argv[i] + 10);
    } else if (strncmp(argv[i], "--restart-limit=", 16) == 0) {
      g_restart_limit = atoi(argv[i] + 16);
      limit_from_cli = true;
    } else if (strncmp(argv[i], "--restart-window=", 17) == 0) {
      g_restart_window_us =
          static_cast<uint64_t>(atoi(argv[i] + 17)) * 1000000;
      window_from_cli = true;
    } else if (strcmp(argv[i], "--recovery-console") == 0) {
      g_recovery_console = true;
    } else {
      fprintf(stderr, "bootstrapd: unknown argument %s\n", argv[i]);
      return 2;
    }
  }

  if (is_pid1) {
    console_stdio();
    (void)mkdir("/tmp", 0755);
    (void)mkdir("/run", 0755);
    (void)mkdir("/var/log", 0755);
  } else if (!g_recovery_console) {
    g_recovery_console = true; /* a hand-run supervisor has a console */
  }

  /* CLI limits win over config; config fills the rest. */
  const int cli_limit = g_restart_limit;
  const uint64_t cli_window = g_restart_window_us;
  read_config(config_path);
  if (limit_from_cli) {
    g_restart_limit = cli_limit;
  }
  if (window_from_cli) {
    g_restart_window_us = cli_window;
  }

  if (g_services.empty() && is_pid1) {
    add_service("init", "/sbin/init", {});
  }
  if (g_services.empty()) {
    fprintf(stderr,
            "usage: bootstrapd [--service name,path[,args...]] ...\n");
    return 2;
  }

  bool console_open = g_recovery_console;
  if (console_open) {
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
      (void)fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }
  }
  logf("pid=%d recovery-console=%s services=%zu restart-limit=%d",
       static_cast<int>(getpid()), g_recovery_console ? "on" : "off",
       g_services.size(), g_restart_limit);
  if (is_pid1) {
    logf("pid1 supervising init; AdAstra runs under it as before");
  }
  print_status();

  std::string pending;
  for (;;) {
    reap_all();
    const uint64_t now = now_us();
    for (Service& s : g_services) {
      if (s.pid < 0 && !s.stopped && !s.failed && now >= s.next_start_us) {
        start_service(s);
      }
    }
    if (!console_open) {
      poll(nullptr, 0, 50);
      continue;
    }
    pollfd pfd{STDIN_FILENO, POLLIN, 0};
    int ready = poll(&pfd, 1, 50);
    if (ready <= 0 || (pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
      continue;
    }
    char buf[512];
    for (;;) {
      ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
      if (n > 0) {
        pending.append(buf, static_cast<size_t>(n));
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
          handle_command(pending.substr(0, nl));
          pending.erase(0, nl + 1);
        }
        continue;
      }
      if (n == 0) {
        console_open = false;
        logf("recovery console EOF; supervision continues");
        break;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      if (errno == EINTR) {
        continue;
      }
      console_open = false;
      logf("recovery console closed: %s", strerror(errno));
      break;
    }
  }
}
