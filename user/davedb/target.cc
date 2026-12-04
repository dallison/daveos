// SPDX-License-Identifier: Apache-2.0

#include "target.h"

#include <dirent.h>
#include <signal.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>

namespace davedb {

namespace {

volatile sig_atomic_t g_interrupted = 0;

void on_sigint(int) { g_interrupted = 1; }

void* as_ptr(uint64_t v) { return reinterpret_cast<void*>(v); }

Status peek(pid_t pid, uint64_t addr, uint64_t* out) {
  errno = 0;
  long word = ptrace(PTRACE_PEEKDATA, pid, as_ptr(addr), nullptr);
  if (word == -1 && errno != 0) {
    return fail("cannot access memory at {:#x}", addr);
  }
  *out = static_cast<uint64_t>(word);
  return {};
}

Status poke(pid_t pid, uint64_t addr, uint64_t word) {
  if (ptrace(PTRACE_POKEDATA, pid, as_ptr(addr), as_ptr(word)) != 0) {
    return fail("cannot write memory at {:#x}", addr);
  }
  return {};
}

Status write_bytes(pid_t pid, uint64_t addr, std::span<const uint8_t> data) {
  size_t done = 0;
  while (done < data.size()) {
    uint64_t at = addr + done;
    uint64_t aligned = at & ~7ull;
    size_t skip = static_cast<size_t>(at - aligned);
    size_t n = std::min(data.size() - done, 8 - skip);
    uint64_t word = 0;
    if (n != 8) {
      if (auto ok = peek(pid, aligned, &word); !ok) {
        return ok;
      }
    }
    memcpy(reinterpret_cast<uint8_t*>(&word) + skip, data.data() + done, n);
    if (auto ok = poke(pid, aligned, word); !ok) {
      return ok;
    }
    done += n;
  }
  return {};
}

struct SignalInfo {
  int number;
  const char* name;
  const char* description;
};

// Linux aarch64 numbering, which DaveOS shares.
constexpr SignalInfo kSignals[] = {
    {SIGHUP, "SIGHUP", "Hangup"},
    {SIGINT, "SIGINT", "Interrupt"},
    {SIGQUIT, "SIGQUIT", "Quit"},
    {SIGILL, "SIGILL", "Illegal instruction"},
    {SIGTRAP, "SIGTRAP", "Trace/breakpoint trap"},
    {SIGABRT, "SIGABRT", "Aborted"},
    {SIGBUS, "SIGBUS", "Bus error"},
    {SIGFPE, "SIGFPE", "Arithmetic exception"},
    {SIGKILL, "SIGKILL", "Killed"},
    {SIGUSR1, "SIGUSR1", "User defined signal 1"},
    {SIGSEGV, "SIGSEGV", "Segmentation fault"},
    {SIGUSR2, "SIGUSR2", "User defined signal 2"},
    {SIGPIPE, "SIGPIPE", "Broken pipe"},
    {SIGALRM, "SIGALRM", "Alarm clock"},
    {SIGTERM, "SIGTERM", "Terminated"},
    {SIGCHLD, "SIGCHLD", "Child status changed"},
    {SIGCONT, "SIGCONT", "Continued"},
    {SIGSTOP, "SIGSTOP", "Stopped (signal)"},
    {SIGTSTP, "SIGTSTP", "Stopped (user)"},
    {SIGTTIN, "SIGTTIN", "Stopped (tty input)"},
    {SIGTTOU, "SIGTTOU", "Stopped (tty output)"},
    {23, "SIGURG", "Urgent I/O condition"},
    {24, "SIGXCPU", "CPU time limit exceeded"},
    {25, "SIGXFSZ", "File size limit exceeded"},
    {26, "SIGVTALRM", "Virtual timer expired"},
    {27, "SIGPROF", "Profiling timer expired"},
    {SIGWINCH, "SIGWINCH", "Window size changed"},
    {29, "SIGIO", "I/O possible"},
    {31, "SIGSYS", "Bad system call"},
};

bool same_ignoring_case(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); i++) {
    char x = a[i];
    char y = b[i];
    if (x >= 'a' && x <= 'z') {
      x = static_cast<char>(x - 'a' + 'A');
    }
    if (y >= 'a' && y <= 'z') {
      y = static_cast<char>(y - 'a' + 'A');
    }
    if (x != y) {
      return false;
    }
  }
  return true;
}

}  // namespace

void install_interrupt_handler() {
  // No SA_RESTART: a wait for the inferior has to come back with EINTR. A
  // handler rather than SIG_IGN, so a launched program starts with the
  // default action.
  struct sigaction sa {};
  sa.sa_handler = on_sigint;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  (void)sigaction(SIGINT, &sa, nullptr);
}

bool interrupt_requested() { return g_interrupted != 0; }

void clear_interrupt() { g_interrupted = 0; }

const char* signal_name(int sig) {
  for (const SignalInfo& s : kSignals) {
    if (s.number == sig) {
      return s.name;
    }
  }
  return "SIG?";
}

const char* signal_description(int sig) {
  for (const SignalInfo& s : kSignals) {
    if (s.number == sig) {
      return s.description;
    }
  }
  return "Unknown signal";
}

int signal_number(std::string_view name) {
  if (name.empty()) {
    return 0;
  }
  if (name[0] >= '0' && name[0] <= '9') {
    int n = 0;
    for (char ch : name) {
      if (ch < '0' || ch > '9' || n >= kSignalCount) {
        return 0;
      }
      n = n * 10 + (ch - '0');
    }
    return n > 0 && n < kSignalCount ? n : 0;
  }
  for (const SignalInfo& s : kSignals) {
    std::string_view full = s.name;
    if (same_ignoring_case(name, full) ||
        same_ignoring_case(name, full.substr(3))) {
      return s.number;
    }
  }
  return 0;
}

Inferior::~Inferior() {
  if (!live()) {
    return;
  }
  if (attached_) {
    (void)detach();
  } else {
    (void)kill();
  }
}

void Inferior::forget() {
  pid_ = -1;
  attached_ = false;
  regs_ = Registers{};
}

Status Inferior::set_options() {
  uintptr_t opts = PTRACE_O_TRACEEXEC | PTRACE_O_TRACECLONE |
                   PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK;
  if (ptrace(PTRACE_SETOPTIONS, pid_, nullptr, as_ptr(opts)) != 0) {
    return fail_errno("ptrace setoptions");
  }
  return {};
}

Result<StopEvent> Inferior::wait() {
  bool nudged = false;
  int st = 0;
  for (;;) {
    pid_t w = waitpid(pid_, &st, 0);
    if (w == pid_) {
      break;
    }
    if (w >= 0) {
      continue;
    }
    if (errno != EINTR) {
      auto err = fail_errno("wait");
      forget();
      return err;
    }
    if (!interrupt_requested() || nudged) {
      continue;
    }
    // Ctrl-C reached the inferior too, and its SIGINT is about to be
    // reported as a stop. Give that a moment; a program that ignores
    // SIGINT gets a SIGSTOP instead.
    bool stopped = false;
    for (int tries = 0; tries < 20 && !stopped; tries++) {
      w = waitpid(pid_, &st, WNOHANG);
      if (w == pid_) {
        stopped = true;
      } else {
        usleep(10000);
      }
    }
    if (stopped) {
      break;
    }
    (void)::kill(pid_, SIGSTOP);
    nudged = true;
  }

  StopEvent ev;
  if (WIFEXITED(st)) {
    ev.kind = StopKind::Exited;
    ev.exit_code = WEXITSTATUS(st);
    forget();
  } else if (WIFSIGNALED(st)) {
    ev.kind = StopKind::Killed;
    ev.signal = WTERMSIG(st);
    forget();
  } else if (WIFSTOPPED(st)) {
    ev.signal = WSTOPSIG(st);
    ev.event = (st >> 16) & 0xff;
    ev.kind = ev.event != 0 ? StopKind::Event : StopKind::Signal;
    uint64_t msg = 0;
    if (ptrace(PTRACE_GETEVENTMSG, pid_, nullptr, &msg) == 0) {
      if (ev.event != 0) {
        ev.message = msg;
      } else {
        ev.tid = static_cast<pid_t>(msg);
      }
    }
    if (nudged && ev.signal == SIGSTOP) {
      ev.signal = SIGINT;  // what the user asked for
    }
    iovec iov{};
    iov.iov_base = &regs_;
    iov.iov_len = sizeof(regs_);
    if (ptrace(PTRACE_GETREGSET, pid_,
               as_ptr(static_cast<uint64_t>(NT_PRSTATUS)), &iov) != 0) {
      return fail_errno("ptrace getregset");
    }
  } else {
    return fail("unexpected wait status {:#x}", st);
  }
  stop_ = ev;
  return ev;
}

Status Inferior::launch(const std::vector<std::string>& argv) {
  if (live()) {
    return fail("a process is already being debugged");
  }
  if (argv.empty()) {
    return fail("no program to run");
  }
  std::vector<char*> args;
  for (const std::string& a : argv) {
    args.push_back(const_cast<char*>(a.c_str()));
  }
  args.push_back(nullptr);

  pid_t pid = fork();
  if (pid < 0) {
    return fail_errno("fork");
  }
  if (pid == 0) {
    if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) < 0) {
      _exit(127);
    }
    // Stop here so the tracer can ask for the exec event first.
    raise(SIGSTOP);
    execvp(args[0], args.data());
    _exit(127);
  }
  pid_ = pid;
  attached_ = false;
  auto first = wait();
  if (!first) {
    return std::unexpected(first.error());
  }
  if (!first->alive()) {
    return fail("{}: the new process did not stop", argv[0]);
  }
  if (auto ok = set_options(); !ok) {
    (void)kill();
    return ok;
  }
  auto at_exec = resume();
  if (!at_exec) {
    return std::unexpected(at_exec.error());
  }
  if (!at_exec->alive()) {
    return fail("{}: cannot execute", argv[0]);
  }
  return {};
}

Status Inferior::attach(pid_t pid) {
  if (live()) {
    return fail("a process is already being debugged");
  }
  if (pid == getpid()) {
    return fail("refusing to attach to myself");
  }
  if (ptrace(PTRACE_ATTACH, pid, nullptr, nullptr) != 0) {
    return fail_errno(std::format("attach {}", pid));
  }
  pid_ = pid;
  attached_ = true;
  auto stop = wait();
  if (!stop) {
    return std::unexpected(stop.error());
  }
  if (!stop->alive()) {
    return fail("process {} is gone", pid);
  }
  return set_options();
}

Status Inferior::detach(int signal) {
  if (!live()) {
    return fail("no process");
  }
  long rc = ptrace(PTRACE_DETACH, pid_, nullptr,
                   as_ptr(static_cast<uint64_t>(signal)));
  int saved = errno;
  forget();
  if (rc != 0) {
    errno = saved;
    return fail_errno("detach");
  }
  return {};
}

Status Inferior::kill() {
  if (!live()) {
    return fail("no process");
  }
  pid_t pid = pid_;
  (void)ptrace(PTRACE_KILL, pid, nullptr, nullptr);
  (void)::kill(pid, SIGKILL);
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  forget();
  return {};
}

Result<StopEvent> Inferior::resume(int signal) {
  if (!live()) {
    return fail("no process");
  }
  if (ptrace(PTRACE_CONT, pid_, nullptr,
             as_ptr(static_cast<uint64_t>(signal))) != 0) {
    return fail_errno("ptrace cont");
  }
  return wait();
}

Result<StopEvent> Inferior::step(int signal) {
  if (!live()) {
    return fail("no process");
  }
  if (ptrace(PTRACE_SINGLESTEP, pid_, nullptr,
             as_ptr(static_cast<uint64_t>(signal))) != 0) {
    return fail_errno("ptrace singlestep");
  }
  return wait();
}

Status Inferior::set_regs(const Registers& regs) {
  if (!live()) {
    return fail("no process");
  }
  Registers copy = regs;
  iovec iov{};
  iov.iov_base = &copy;
  iov.iov_len = sizeof(copy);
  if (ptrace(PTRACE_SETREGSET, pid_,
             as_ptr(static_cast<uint64_t>(NT_PRSTATUS)), &iov) != 0) {
    return fail_errno("ptrace setregset");
  }
  regs_ = regs;
  return {};
}

Status Inferior::read_word(uint64_t addr, uint64_t* out) const {
  return peek(pid_, addr, out);
}

Status Inferior::read(uint64_t addr, std::span<uint8_t> out) const {
  if (!live()) {
    return fail("no process");
  }
  size_t done = 0;
  while (done < out.size()) {
    uint64_t at = addr + done;
    uint64_t aligned = at & ~7ull;
    size_t skip = static_cast<size_t>(at - aligned);
    size_t n = std::min(out.size() - done, 8 - skip);
    uint64_t word = 0;
    if (auto ok = read_word(aligned, &word); !ok) {
      return fail("cannot access memory at {:#x}", at);
    }
    memcpy(out.data() + done, reinterpret_cast<uint8_t*>(&word) + skip, n);
    done += n;
  }
  return {};
}

Status Inferior::write(uint64_t addr, std::span<const uint8_t> data) {
  if (!live()) {
    return fail("no process");
  }
  return write_bytes(pid_, addr, data);
}

Result<std::string> Inferior::read_cstring(uint64_t addr, size_t limit) const {
  std::string out;
  while (out.size() < limit) {
    uint64_t at = addr + out.size();
    uint64_t aligned = at & ~7ull;
    uint64_t word = 0;
    if (auto ok = read_word(aligned, &word); !ok) {
      if (out.empty()) {
        return fail("cannot access memory at {:#x}", at);
      }
      return out;
    }
    const char* bytes = reinterpret_cast<const char*>(&word);
    for (size_t i = static_cast<size_t>(at - aligned); i < 8; i++) {
      if (bytes[i] == 0 || out.size() >= limit) {
        return out;
      }
      out.push_back(bytes[i]);
    }
  }
  return out;
}

std::vector<pid_t> Inferior::threads() const {
  std::vector<pid_t> out;
  if (!live()) {
    return out;
  }
  std::string path = std::format("/proc/{}/task", pid_);
  DIR* d = opendir(path.c_str());
  if (d == nullptr) {
    return out;
  }
  while (dirent* ent = readdir(d)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
      continue;
    }
    out.push_back(static_cast<pid_t>(atoi(ent->d_name)));
  }
  closedir(d);
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<Mapping> Inferior::mappings() const {
  std::vector<Mapping> out;
  if (!live()) {
    return out;
  }
  std::string path = std::format("/proc/{}/maps", pid_);
  FILE* f = fopen(path.c_str(), "r");
  if (f == nullptr) {
    return out;
  }
  char line[512];
  while (fgets(line, sizeof(line), f) != nullptr) {
    unsigned long long lo = 0;
    unsigned long long hi = 0;
    char perms[8] = {};
    int consumed = 0;
    // start-end perms offset dev inode [name]
    if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &lo, &hi, perms,
               &consumed) < 3) {
      continue;
    }
    Mapping m;
    m.lo = lo;
    m.hi = hi;
    m.perms = perms;
    if (consumed > 0) {
      m.name = line + consumed;
      while (!m.name.empty() &&
             (m.name.back() == '\n' || m.name.back() == ' ')) {
        m.name.pop_back();
      }
    }
    out.push_back(std::move(m));
  }
  fclose(f);
  return out;
}

std::string Inferior::exe_path() const {
  if (!live()) {
    return {};
  }
  std::string link = std::format("/proc/{}/exe", pid_);
  char buf[512];
  ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
  if (n <= 0) {
    return {};
  }
  return std::string(buf, static_cast<size_t>(n));
}

Result<uint64_t> Inferior::text_base() const {
  bool found = false;
  uint64_t lowest = 0;
  for (const Mapping& m : mappings()) {
    // The kernel labels the program's own mappings with its path. Shared
    // objects and anonymous memory carry no path.
    if (m.perms.find('x') == std::string::npos || m.name.empty() ||
        m.name[0] == '[') {
      continue;
    }
    if (!found || m.lo < lowest) {
      lowest = m.lo;
      found = true;
    }
  }
  if (!found) {
    return fail("process {} has no program text mapped", pid_);
  }
  return lowest;
}

Status Inferior::release_child(pid_t pid,
                               std::span<const CodePatch> restore) {
  int st = 0;
  pid_t w;
  do {
    w = waitpid(pid, &st, 0);
  } while (w < 0 && errno == EINTR);
  if (w != pid || !WIFSTOPPED(st)) {
    return fail("forked process {} did not stop", pid);
  }
  Status result;
  for (const CodePatch& patch : restore) {
    uint32_t insn = patch.insn;
    uint32_t n = patch.size >= 1 && patch.size <= 4 ? patch.size : 4;
    auto ok = write_bytes(
        pid, patch.addr,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&insn), n));
    if (!ok && result) {
      result = ok;
    }
  }
  if (ptrace(PTRACE_DETACH, pid, nullptr, nullptr) != 0) {
    return fail_errno(std::format("detach {}", pid));
  }
  return result;
}

}  // namespace davedb
