/*
 * /bin/strace — print system calls via PTRACE_SYSCALL.
 *
 *   strace [-f] [-n COUNT] [-t SECONDS] [-p PID] [command [args...]]
 *
 * -n stops after COUNT finished calls. -t detaches after SECONDS even if
 * a call is still blocked. -f follows forks. Each line is one finished
 * call; a call still inside the kernel at detach is reported unfinished.
 * The thread id in brackets is the DaveOS thread that entered the call.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <format>
#include <print>
#include <string>
#include <vector>

namespace {

volatile sig_atomic_t g_timed_out = 0;

void on_alarm(int) { g_timed_out = 1; }

struct Pending {
  uint32_t tid = 0;
  bool in_call = false;
  uint64_t nr = 0;
  uint64_t arg[6]{};
};

struct Tally {
  uint64_t nr = 0;
  uint32_t n = 0;
};

Pending* pending_for(std::vector<Pending>* v, uint32_t tid) {
  for (Pending& p : *v) {
    if (p.tid == tid) {
      return &p;
    }
  }
  v->push_back(Pending{});
  v->back().tid = tid;
  return &v->back();
}

void tally_add(std::vector<Tally>* v, uint64_t nr) {
  for (Tally& t : *v) {
    if (t.nr == nr) {
      t.n++;
      return;
    }
  }
  v->push_back(Tally{nr, 1});
}

const char* sys_name(uint64_t nr) {
  switch (nr) {
    case SYS_read:
      return "read";
    case SYS_write:
      return "write";
    case SYS_readv:
      return "readv";
    case SYS_writev:
      return "writev";
    case SYS_openat:
      return "openat";
    case SYS_close:
      return "close";
    case SYS_lseek:
      return "lseek";
    case SYS_dup:
      return "dup";
    case SYS_dup3:
      return "dup3";
    case SYS_pipe2:
      return "pipe2";
    case SYS_fcntl:
      return "fcntl";
    case SYS_ioctl:
      return "ioctl";
    case SYS_newfstatat:
      return "newfstatat";
    case SYS_fstat:
      return "fstat";
    case SYS_getdents64:
      return "getdents64";
    case SYS_brk:
      return "brk";
    case SYS_mmap:
      return "mmap";
    case SYS_munmap:
      return "munmap";
    case SYS_mprotect:
      return "mprotect";
    case SYS_madvise:
      return "madvise";
    case SYS_mincore:
      return "mincore";
    case SYS_clone:
      return "clone";
    case SYS_execve:
      return "execve";
    case SYS_exit:
      return "exit";
    case SYS_exit_group:
      return "exit_group";
    case SYS_wait4:
      return "wait4";
    case SYS_getpid:
      return "getpid";
    case SYS_gettid:
      return "gettid";
    case SYS_getppid:
      return "getppid";
    case SYS_kill:
      return "kill";
    case SYS_tkill:
      return "tkill";
    case SYS_tgkill:
      return "tgkill";
    case SYS_rt_sigaction:
      return "rt_sigaction";
    case SYS_rt_sigprocmask:
      return "rt_sigprocmask";
    case SYS_rt_sigreturn:
      return "rt_sigreturn";
    case SYS_sched_yield:
      return "sched_yield";
    case SYS_nanosleep:
      return "nanosleep";
    case SYS_clock_nanosleep:
      return "clock_nanosleep";
    case SYS_timer_getoverrun:
      return "timer_getoverrun";
    case SYS_sched_setparam:
      return "sched_setparam";
    case SYS_sched_get_priority_min:
      return "sched_get_priority_min";
    case SYS_sched_get_priority_max:
      return "sched_get_priority_max";
    case SYS_sched_rr_get_interval:
      return "sched_rr_get_interval";
    case SYS_clock_gettime:
      return "clock_gettime";
    case SYS_clock_settime:
      return "clock_settime";
    case SYS_clock_getres:
      return "clock_getres";
    case SYS_gettimeofday:
      return "gettimeofday";
    case SYS_settimeofday:
      return "settimeofday";
    case SYS_futex:
      return "futex";
    case SYS_ppoll:
      return "ppoll";
    case SYS_pselect6:
      return "pselect6";
    case SYS_epoll_create1:
      return "epoll_create1";
    case SYS_epoll_ctl:
      return "epoll_ctl";
    case SYS_epoll_pwait:
      return "epoll_pwait";
    case SYS_socket:
      return "socket";
    case SYS_bind:
      return "bind";
    case SYS_listen:
      return "listen";
    case SYS_accept:
      return "accept";
    case SYS_connect:
      return "connect";
    case SYS_sendto:
      return "sendto";
    case SYS_recvfrom:
      return "recvfrom";
    case SYS_sendmsg:
      return "sendmsg";
    case SYS_recvmsg:
      return "recvmsg";
    case SYS_shutdown:
      return "shutdown";
    case SYS_setsockopt:
      return "setsockopt";
    case SYS_getsockopt:
      return "getsockopt";
    case SYS_getsockname:
      return "getsockname";
    case SYS_getpeername:
      return "getpeername";
    case SYS_ptrace:
      return "ptrace";
    case SYS_getrandom:
      return "getrandom";
    case SYS_prlimit64:
      return "prlimit64";
    case SYS_statx:
      return "statx";
    case SYS_getcwd:
      return "getcwd";
    case SYS_chdir:
      return "chdir";
    case SYS_unlinkat:
      return "unlinkat";
    case SYS_mkdirat:
      return "mkdirat";
    case SYS_readlinkat:
      return "readlinkat";
    case SYS_faccessat:
      return "faccessat";
    case DAVEOS_SYS_SUBSPACE_OPEN:
      return "subspace_open";
    case DAVEOS_SYS_SUBSPACE_CALL:
      return "subspace_call";
    case DAVEOS_SYS_SUBSPACE_CLOSE:
      return "subspace_close";
    case DAVEOS_SYS_SELECT:
      return "select";
    case DAVEOS_SYS_THREAD_CREATE:
      return "thread_create";
    case DAVEOS_SYS_THREAD_GETATTR:
      return "thread_getattr";
    case DAVEOS_SYS_THREAD_SLEEP:
      return "thread_sleep";
    case DAVEOS_SYS_THREAD_EXIT:
      return "thread_exit";
    case DAVEOS_SYS_MONOTONIC_TIME:
      return "monotonic_time";
    case DAVEOS_SYS_REALTIME_TIME:
      return "realtime_time";
    case DAVEOS_SYS_ADDR_WAIT:
      return "addr_wait";
    case DAVEOS_SYS_ADDR_WAKE:
      return "addr_wake";
    case DAVEOS_SYS_SET_TP:
      return "set_tp";
    case DAVEOS_SYS_GET_TP:
      return "get_tp";
    default:
      return nullptr;
  }
}

std::string name_of(uint64_t nr) {
  if (const char* n = sys_name(nr); n != nullptr) {
    return n;
  }
  return std::format("syscall_{}", nr);
}

const char* err_name(int64_t neg) {
  switch (static_cast<int>(-neg)) {
    case 1:
      return "EPERM";
    case 2:
      return "ENOENT";
    case 3:
      return "ESRCH";
    case 4:
      return "EINTR";
    case 5:
      return "EIO";
    case 6:
      return "ENXIO";
    case 9:
      return "EBADF";
    case 11:
      return "EAGAIN";
    case 12:
      return "ENOMEM";
    case 13:
      return "EACCES";
    case 14:
      return "EFAULT";
    case 16:
      return "EBUSY";
    case 17:
      return "EEXIST";
    case 20:
      return "ENOTDIR";
    case 21:
      return "EISDIR";
    case 22:
      return "EINVAL";
    case 25:
      return "ENOTTY";
    case 28:
      return "ENOSPC";
    case 29:
      return "ESPIPE";
    case 32:
      return "EPIPE";
    case 35:
      return "EDEADLK";
    case 38:
      return "ENOSYS";
    case 40:
      return "ELOOP";
    case 95:
      return "ENOTSUP";
    case 98:
      return "EADDRINUSE";
    case 110:
      return "ETIMEDOUT";
    case 111:
      return "ECONNREFUSED";
    case 115:
      return "EINPROGRESS";
    default:
      return nullptr;
  }
}

void print_arg(uint64_t v) {
  int64_t s = static_cast<int64_t>(v);
  if (s >= -4096 && s < 4096) {
    std::print("{}", s);
  } else {
    std::print("{:#x}", v);
  }
}

void print_args(const uint64_t* arg) {
  for (int i = 0; i < 6; i++) {
    if (i != 0) {
      std::print(", ");
    }
    print_arg(arg[i]);
  }
}

void print_epoll_fds(pid_t pid, uint64_t events, int64_t count) {
  if (count <= 0 || events == 0) {
    return;
  }
  int n = count > 8 ? 8 : static_cast<int>(count);
  std::print(" fds=");
  for (int i = 0; i < n; i++) {
    long word = ptrace(PTRACE_PEEKDATA, pid,
                       reinterpret_cast<void*>(events + static_cast<uint64_t>(i) * 16 + 8),
                       nullptr);
    if (i != 0) {
      std::print(",");
    }
    std::print("{}", static_cast<int>(static_cast<uint64_t>(word)));
  }
}

void print_result(int64_t ret) {
  if (ret < 0 && ret > -4096) {
    if (const char* e = err_name(ret); e != nullptr) {
      std::println(" = -{}", e);
      return;
    }
  }
  std::println(" = {}", ret);
}

bool read_regs(pid_t pid, user_pt_regs* regs) {
  iovec iov{};
  iov.iov_base = regs;
  iov.iov_len = sizeof(*regs);
  return ptrace(PTRACE_GETREGSET, pid, reinterpret_cast<void*>(static_cast<intptr_t>(NT_PRSTATUS)),
                &iov) == 0;
}

uint32_t read_tid(pid_t pid) {
  uint64_t msg = 0;
  if (ptrace(PTRACE_GETEVENTMSG, pid, nullptr, &msg) != 0) {
    return 0;
  }
  return static_cast<uint32_t>(msg);
}

const char* sig_name(int sig) {
  switch (sig) {
    case SIGINT:
      return "SIGINT";
    case SIGQUIT:
      return "SIGQUIT";
    case SIGILL:
      return "SIGILL";
    case SIGTRAP:
      return "SIGTRAP";
    case SIGBUS:
      return "SIGBUS";
    case SIGFPE:
      return "SIGFPE";
    case SIGKILL:
      return "SIGKILL";
    case SIGUSR1:
      return "SIGUSR1";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGUSR2:
      return "SIGUSR2";
    case SIGALRM:
      return "SIGALRM";
    case SIGTERM:
      return "SIGTERM";
    case SIGCHLD:
      return "SIGCHLD";
    case SIGCONT:
      return "SIGCONT";
    case SIGSTOP:
      return "SIGSTOP";
    case SIGTSTP:
      return "SIGTSTP";
    case SIGTTIN:
      return "SIGTTIN";
    case SIGTTOU:
      return "SIGTTOU";
    case SIGWINCH:
      return "SIGWINCH";
    default:
      return nullptr;
  }
}

void print_unfinished(const std::vector<Pending>& pending) {
  for (const Pending& p : pending) {
    if (!p.in_call) {
      continue;
    }
    std::print("[{}] {}(", p.tid, name_of(p.nr));
    print_args(p.arg);
    std::println(") <unfinished>");
  }
}

void print_summary(const std::vector<Tally>& tally, uint32_t exits) {
  std::println("--- {} finished call{}", exits, exits == 1 ? "" : "s");
  for (const Tally& t : tally) {
    std::println("{:6} {}", t.n, name_of(t.nr));
  }
}

bool cont_syscall(pid_t pid, int deliver) {
  return ptrace(PTRACE_SYSCALL, pid, nullptr,
                reinterpret_cast<void*>(static_cast<intptr_t>(deliver))) == 0;
}

void usage() {
  std::println(stderr, "usage: strace [-f] [-n COUNT] [-t SECONDS] [-p PID] [command [args...]]");
}

}  // namespace

int main(int argc, char** argv) {
  bool follow = false;
  bool have_pid = false;
  pid_t pid = 0;
  uint32_t limit = 0;
  unsigned seconds = 0;
  int argi = 1;
  while (argi < argc && argv[argi] != nullptr && argv[argi][0] == '-') {
    const char* a = argv[argi];
    if (std::strcmp(a, "--") == 0) {
      argi++;
      break;
    }
    if (std::strcmp(a, "-f") == 0) {
      follow = true;
      argi++;
      continue;
    }
    const char* val = nullptr;
    char flag = 0;
    if ((a[1] == 'n' || a[1] == 't' || a[1] == 'p') && a[2] == '\0' &&
        argi + 1 < argc) {
      flag = a[1];
      val = argv[argi + 1];
    } else if ((a[1] == 'n' || a[1] == 't' || a[1] == 'p') && a[2] != '\0') {
      flag = a[1];
      val = a + 2;
    }
    if (flag == 'n' || flag == 't' || flag == 'p') {
      char* end = nullptr;
      unsigned long n = std::strtoul(val, &end, 10);
      if (end == val || *end != '\0') {
        usage();
        return 1;
      }
      if (flag == 'n') {
        limit = static_cast<uint32_t>(n);
      } else if (flag == 't') {
        seconds = static_cast<unsigned>(n);
      } else {
        pid = static_cast<pid_t>(n);
        have_pid = true;
      }
      argi += (val == argv[argi + 1]) ? 2 : 1;
      continue;
    }
    usage();
    return 1;
  }

  if (have_pid == (argi < argc)) {
    usage();
    return 1;
  }

  if (!have_pid) {
    pid = fork();
    if (pid < 0) {
      std::println(stderr, "strace: fork: {}", std::strerror(errno));
      return 1;
    }
    if (pid == 0) {
      if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) {
        _exit(127);
      }
      raise(SIGSTOP);
      execvp(argv[argi], argv + argi);
      _exit(127);
    }
  } else if (ptrace(PTRACE_ATTACH, pid, nullptr, nullptr) != 0) {
    std::println(stderr, "strace: attach {}: {}", pid, std::strerror(errno));
    return 1;
  }

  int st = 0;
  if (waitpid(pid, &st, WUNTRACED) != pid || !WIFSTOPPED(st)) {
    std::println(stderr, "strace: did not stop");
    return 1;
  }

  unsigned opts = PTRACE_O_TRACESYSGOOD;
  if (follow) {
    opts |= PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
            PTRACE_O_TRACEEXEC | PTRACE_O_TRACEEXIT;
  }
  if (ptrace(PTRACE_SETOPTIONS, pid, nullptr,
             reinterpret_cast<void*>(static_cast<uintptr_t>(opts))) != 0) {
    std::println(stderr, "strace: setoptions: {}", std::strerror(errno));
    return 1;
  }
  if (!cont_syscall(pid, 0)) {
    std::println(stderr, "strace: syscall: {}", std::strerror(errno));
    return 1;
  }

  if (seconds != 0) {
    struct sigaction sa{};
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, nullptr);
    alarm(seconds);
  }

  std::vector<Pending> pending;
  std::vector<Tally> tally;
  uint32_t exits = 0;
  pid_t root = pid;

  while (limit == 0 || exits < limit) {
    st = 0;
    pid_t w = waitpid(follow ? -1 : root, &st, WUNTRACED);
    if (w < 0) {
      if (errno == EINTR) {
        if (g_timed_out) {
          break;
        }
        continue;
      }
      std::println(stderr, "strace: wait: {}", std::strerror(errno));
      break;
    }
    if (WIFEXITED(st) || WIFSIGNALED(st)) {
      if (WIFEXITED(st)) {
        std::println("--- pid {} exited {} ---", w, WEXITSTATUS(st));
      } else {
        std::println("--- pid {} killed by signal {} ---", w, WTERMSIG(st));
      }
      if (w == root || !follow) {
        root = -1;
        break;
      }
      continue;
    }
    if (!WIFSTOPPED(st)) {
      continue;
    }

    int event = (st >> 16) & 0xff;
    int sig = WSTOPSIG(st);
    if (event != 0) {
      uint64_t msg = 0;
      (void)ptrace(PTRACE_GETEVENTMSG, w, nullptr, &msg);
      std::println("--- pid {} event {} msg {} ---", w, event, msg);
      if (!cont_syscall(w, 0)) {
        break;
      }
      continue;
    }
    if ((sig & 0x80) != 0 && (sig & 0x7f) == SIGTRAP) {
      user_pt_regs regs{};
      if (!read_regs(w, &regs)) {
        std::println(stderr, "strace: getregset: {}", std::strerror(errno));
        break;
      }
      uint32_t tid = read_tid(w);
      Pending* call = pending_for(&pending, tid);
      if (!call->in_call || regs.regs[8] != call->nr) {
        if (call->in_call) {
          std::print("[{}] {}(", call->tid, name_of(call->nr));
          print_args(call->arg);
          std::println(") <missed exit>");
        }
        call->in_call = true;
        call->nr = regs.regs[8];
        for (int i = 0; i < 6; i++) {
          call->arg[i] = regs.regs[i];
        }
      } else {
        std::print("[{}] {}(", call->tid, name_of(call->nr));
        print_args(call->arg);
        std::print(")");
        if (call->nr == SYS_epoll_pwait) {
          print_epoll_fds(w, call->arg[1], static_cast<int64_t>(regs.regs[0]));
        }
        print_result(static_cast<int64_t>(regs.regs[0]));
        tally_add(&tally, call->nr);
        call->in_call = false;
        exits++;
      }
      if (limit != 0 && exits >= limit) {
        break;
      }
      if (!cont_syscall(w, 0)) {
        break;
      }
      continue;
    }

    int deliver = sig == SIGSTOP ? 0 : (sig & 0x7f);
    if (const char* sn = sig_name(deliver); sn != nullptr && deliver != 0) {
      std::println("--- {} ---", sn);
    } else if (deliver != 0) {
      std::println("--- signal {} ---", deliver);
    }
    if (!cont_syscall(w, deliver)) {
      break;
    }
  }

  if (g_timed_out) {
    std::println("--- timed out ---");
  }
  print_unfinished(pending);
  print_summary(tally, exits);

  if (root > 0) {
    (void)ptrace(PTRACE_DETACH, root, nullptr, nullptr);
  }
  return 0;
}
