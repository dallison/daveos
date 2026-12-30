/*
 * /sbin/init — pid 1. Starts AdAstra (one process: StageZero, Capcom and
 * Flight Director) then reaps children. FlightDirector autostarts subsystems
 * from /etc/flight (network, telnetd, getty, …).
 */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

bool profile_adastra() {
#ifdef DAVEOS_PROFILE_ADASTRA
  return true;
#else
  return access("/etc/profile-adastra", F_OK) == 0;
#endif
}

uint64_t now_us() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

/* Mirror only this launch's linker diagnostics, after the readiness
 * timestamp so serial output doesn't count towards service startup. */
void report_startup(int fd, off_t offset, uint64_t start, uint64_t ready) {
  std::printf("init: adastra us total=%lu\n", ready - start);
  /* Phase marks plus an optional touchmap hex dump (~3KiB). */
  char buf[16384];
  if (offset < 0) {
    return;
  }
  ssize_t n = pread(fd, buf, sizeof(buf) - 1, offset);
  if (n <= 0) {
    return;
  }
  buf[n] = '\0';
  const char* marker = "ld: handoff_us=";
  uint64_t handoff = 0;
  for (char* line = buf; *line;) {
    char* end = std::strchr(line, '\n');
    if (!end) {
      break;
    }
    *end = '\0';
    if (std::strncmp(line, marker, std::strlen(marker)) == 0) {
      handoff = std::strtoull(line + std::strlen(marker), nullptr, 10);
    } else if (std::strncmp(line, "ld: ", 4) == 0) {
      std::printf("adastra %s\n", line);
    } else if (std::strncmp(line, "adastra: ", 9) == 0) {
      std::printf("%s\n", line);
    }
    line = end + 1;
  }
  if (handoff != 0 && start <= handoff && handoff <= ready) {
    std::printf("init: adastra us to_entry=%lu entry_to_ready=%lu\n",
                handoff - start, ready - handoff);
  }
}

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

pid_t spawn(const char* path, char* const argv[], int close_in_child = -1,
            int log_fd = -1, bool profile = false) {
  pid_t pid = fork();
  if (pid < 0) {
    std::printf("init: fork failed for %s\n", path);
    return -1;
  }
  if (pid == 0) {
    if (close_in_child >= 0) {
      close(close_in_child);
    }
    if (log_fd >= 0) {
      (void)dup2(log_fd, STDOUT_FILENO);
      (void)dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) {
        close(log_fd);
      }
    }
    if (profile) {
      setenv("DAVEOS_EXEC_PROFILE", path, 1);
    }
    execv(path, argv);
    std::printf("init: exec %s failed\n", path);
    _exit(127);
  }
  return pid;
}

bool spawn_and_wait_notify(const char* path, char* const argv[],
                           int notify_slot, int log_fd, bool profile) {
  int pfd[2] = {-1, -1};
  if (pipe(pfd) < 0) {
    std::printf("init: pipe failed for %s\n", path);
    return false;
  }
  char flag[32];
  std::snprintf(flag, sizeof(flag), "--notify_fd=%d", pfd[1]);
  /* argv[notify_slot] is reserved for the --notify_fd flag. */
  const_cast<char**>(argv)[notify_slot] = flag;

  off_t offset = profile && log_fd >= 0 ? lseek(log_fd, 0, SEEK_END) : -1;
  uint64_t start = profile ? now_us() : 0;
  pid_t pid = spawn(path, argv, pfd[0], log_fd, profile);
  close(pfd[1]);
  if (pid < 0) {
    close(pfd[0]);
    return false;
  }

  uint64_t val = 0;
  ssize_t n = read(pfd[0], &val, sizeof(val));
  uint64_t ready = profile ? now_us() : 0;
  if (n <= 0) {
    close(pfd[0]);
    std::printf("init: %s exited before notifying readiness\n", path);
    return false;
  }
  if (profile) {
    /* Second word arrives after buffered phase marks are flushed. */
    n = read(pfd[0], &val, sizeof(val));
    close(pfd[0]);
    if (n <= 0) {
      std::printf("init: %s exited before flushing profile marks\n", path);
      return false;
    }
    report_startup(log_fd, offset, start, ready);
  } else {
    close(pfd[0]);
  }
  return true;
}

}  // namespace

int main() {
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGQUIT, SIG_IGN);
  (void)signal(SIGTSTP, SIG_IGN);
  (void)signal(SIGPIPE, SIG_IGN);

  console_stdio();
  (void)mkdir("/tmp", 0755);
  (void)mkdir("/run", 0755);
  (void)mkdir("/var", 0755);
  (void)mkdir("/var/log", 0755);

  /* /etc/fstab. The kernel has already mounted proc, sys, and the
   * early tmpfs points; this covers the rest (today, tmpfs on /run). */
  {
    char* mount_argv[] = {
        const_cast<char*>("/sbin/mount"),
        const_cast<char*>("-a"),
        nullptr,
    };
    pid_t mount_pid = spawn("/sbin/mount", mount_argv);
    if (mount_pid > 0) {
      int mount_status = 0;
      if (waitpid(mount_pid, &mount_status, 0) < 0 ||
          !WIFEXITED(mount_status) || WEXITSTATUS(mount_status) != 0) {
        std::printf("init: mount -a failed\n");
      }
    }
  }

  bool profile = profile_adastra();
  /* Log on tmpfs (/run): info lines during Start were ~200ms each on SD. */
  int log_fd = open("/run/adastra.log",
                    (profile ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND, 0644);
  if (log_fd < 0) {
    std::printf("init: open /run/adastra.log failed; logging to console\n");
  }

  /* When AdAstra is excluded (e.g. rtos build profile), fall back to
   * spawning /sbin/getty (or /bin/sh) directly on the console. */
  if (access("/bin/adastra", X_OK) != 0) {
    if (log_fd >= 0) {
      close(log_fd);
    }
    const char* fallback = (access("/sbin/getty", X_OK) == 0) ? "/sbin/getty" : "/bin/sh";
    std::printf("init: /bin/adastra not installed; spawning %s\n", fallback);
    for (;;) {
      pid_t pid = fork();
      if (pid == 0) {
        char* argv[] = {const_cast<char*>(fallback), nullptr};
        execv(fallback, argv);
        _exit(127);
      }
      if (pid > 0) {
        for (;;) {
          int status = 0;
          pid_t w = waitpid(-1, &status, 0);
          if (w == pid) break;
          if (w < 0) sleep(1);
        }
        /* Avoid a hot fork/exec spin if the fallback binary is missing. */
        sleep(1);
      } else {
        sleep(1);
      }
    }
  }

  std::printf("init: starting AdAstra (adastra: stagezero, capcom, flight_director)\n");

  /* One process runs StageZero, Capcom and Flight Director. They talk over
   * the Unix sockets /tmp/adastra.{stagezero,capcom,flight} (abstract names),
   * so AdAstra does not depend on the network services it starts. Keep
   * etc/flight/computes in step if --socket_prefix is ever passed. */
  char* adastra_argv[] = {
      const_cast<char*>("/bin/adastra"),
      const_cast<char*>("--config_root_dir=/etc/flight"),
      const_cast<char*>("--logdir=/run"),
      const_cast<char*>("--capcom_log_file=/run/capcom.pb"),
      const_cast<char*>("--log_level=info"),
      nullptr, /* --notify_fd=...: written once Flight Director is up */
      nullptr,
  };
  std::printf("init: exec /bin/adastra...\n");
  if (!spawn_and_wait_notify("/bin/adastra", adastra_argv, 5, log_fd, profile)) {
    return 1;
  }
  if (log_fd >= 0) {
    close(log_fd);
  }
  std::printf("init: adastra ready; reaping\n");

  /* Pid 1: reap orphans forever. Autostarted getty is restarted by Capcom. */
  for (;;) {
    int status = 0;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) {
      sleep(1);
    }
  }
}
