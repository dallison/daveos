/*
 * /sbin/init — pid 1. Starts AdAstra (one process: StageZero, Capcom and
 * Flight Director), restarts it if it dies, and reaps children.
 * FlightDirector autostarts subsystems from /etc/flight (network,
 * telnetd, getty, …).
 */
#include <dirent.h>
#include <errno.h>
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

pid_t root_driver = -1;
pid_t root_blk_driver = -1;

pid_t reap_child(int* status, int flags) {
  pid_t pid = waitpid(-1, status, flags);
  if (pid > 1 && (pid == root_driver || pid == root_blk_driver)) {
    std::printf("init: %s exited; root unavailable, reboot required\n",
                pid == root_driver ? "ext4d" : "virtioblkd");
    // No executable can be restarted from the dead mount. Continue to
    // reap remaining children, including clients observing I/O errors.
    for (;;) {
      if (waitpid(-1, status, 0) < 0 && errno != EINTR) sleep(1);
    }
  }
  return pid;
}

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

ssize_t read_file_limited(const char* path, char* buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return -1;
  }
  size_t done = 0;
  while (done < cap) {
    ssize_t n = read(fd, buf + done, cap - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    done += static_cast<size_t>(n);
  }
  close(fd);
  return static_cast<ssize_t>(done);
}

void reap_any_nonblocking() {
  int status = 0;
  while (reap_child(&status, WNOHANG) > 0) {
  }
}

void sleep_reaping(int seconds) {
  for (int elapsed_ms = 0; elapsed_ms < seconds * 1000; elapsed_ms += 100) {
    reap_any_nonblocking();
    usleep(100000);
  }
  reap_any_nonblocking();
}

/* Signal every live process in session |sid|. Returns how many there were. */
size_t signal_session(pid_t sid, int sig) {
  DIR* dir = opendir("/proc");
  if (dir == nullptr) {
    return 0;
  }
  size_t count = 0;
  struct dirent* entry = nullptr;
  while ((entry = readdir(dir)) != nullptr) {
    char* end = nullptr;
    long value = std::strtol(entry->d_name, &end, 10);
    if (end == entry->d_name || *end != '\0') {
      continue;
    }
    pid_t pid = static_cast<pid_t>(value);
    if (pid <= 1 || pid == getpid() || getsid(pid) != sid) {
      continue;
    }
    count++;
    if (sig != 0) {
      kill(pid, sig);
    }
  }
  closedir(dir);
  return count;
}

/* Wait up to |tenths| tenths of a second for session |sid| to empty,
 * sending |sig| (if not 0) to whatever is left on each pass. */
bool session_gone(pid_t sid, int sig, int tenths) {
  for (int i = 0; i < tenths; i++) {
    reap_any_nonblocking();
    if (signal_session(sid, sig) == 0) {
      return true;
    }
    usleep(100000);
  }
  reap_any_nonblocking();
  return signal_session(sid, 0) == 0;
}

/*
 * A dead AdAstra leaves the services it started running: they would hold
 * the net/netnic endpoints, listening ports and console that the next
 * AdAstra's copies need. Each AdAstra leads its own session (see spawn()),
 * which its services share. Login and SSH sessions have their own; getty
 * hangs up its login when stopped.
 */
void stop_leftover_services(pid_t sid) {
  const size_t count = signal_session(sid, SIGTERM);
  if (count == 0) {
    return;
  }
  std::printf("init: stopping %zu leftover service process(es)\n", count);
  if (!session_gone(sid, 0, 20) && !session_gone(sid, SIGKILL, 10)) {
    std::printf("init: some leftover services did not stop\n");
  }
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
            int log_fd = -1, bool profile = false,
            bool new_session = false) {
  pid_t pid = fork();
  if (pid < 0) {
    std::printf("init: fork failed for %s\n", path);
    return -1;
  }
  if (pid == 0) {
    if (new_session) {
      (void)setsid();
    }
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

bool read_with_retry(int fd, void* buf, size_t len) {
  char* p = static_cast<char*>(buf);
  size_t done = 0;
  while (done < len) {
    ssize_t n = read(fd, p + done, len - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

bool spawn_and_wait_notify(const char* path, char* const argv[],
                           int notify_slot, int log_fd, bool profile,
                           pid_t* child_pid) {
  if (child_pid != nullptr) {
    *child_pid = -1;
  }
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
  pid_t pid = spawn(path, argv, pfd[0], log_fd, profile,
                    /*new_session=*/true);
  if (child_pid != nullptr) {
    *child_pid = pid;
  }
  close(pfd[1]);
  if (pid < 0) {
    close(pfd[0]);
    return false;
  }

  uint64_t val = 0;
  bool ok = read_with_retry(pfd[0], &val, sizeof(val));
  uint64_t ready = profile ? now_us() : 0;
  if (!ok) {
    close(pfd[0]);
    std::printf("init: %s exited before notifying readiness\n", path);
    return false;
  }
  if (profile) {
    /* Second word arrives after buffered phase marks are flushed. */
    ok = read_with_retry(pfd[0], &val, sizeof(val));
    close(pfd[0]);
    if (!ok) {
      std::printf("init: %s exited before flushing profile marks\n", path);
      return false;
    }
    report_startup(log_fd, offset, start, ready);
  } else {
    close(pfd[0]);
  }
  return true;
}

/*
 * Start AdAstra, retrying with backoff until it reports readiness.  A
 * failed attempt is killed and reaped first so a retry never has two
 * AdAstras (or their services) to fight over.
 */
void start_adastra(char* const argv[], int notify_slot, int log_fd,
                   bool profile, pid_t* adastra_pid) {
  int delay_secs = 1;
  for (;;) {
    pid_t pid = -1;
    if (spawn_and_wait_notify("/bin/adastra", argv, notify_slot, log_fd,
                              profile, &pid)) {
      *adastra_pid = pid;
      return;
    }
    std::printf("init: AdAstra failed to start; retrying in %ds\n",
                delay_secs);
    if (pid > 0) {
      kill(pid, SIGKILL);
      int status = 0;
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      stop_leftover_services(pid);
    }
    sleep_reaping(delay_secs);
    if (delay_secs < 60) {
      delay_secs *= 2;
    }
  }
}

}  // namespace

int main() {
  if (const char* pid = std::getenv("DAVEOS_ROOT_EXT4D_PID")) {
    root_driver = std::atoi(pid);
    unsetenv("DAVEOS_ROOT_EXT4D_PID");
  }
  if (const char* pid = std::getenv("DAVEOS_ROOT_BLKD_PID")) {
    root_blk_driver = std::atoi(pid);
    unsetenv("DAVEOS_ROOT_BLKD_PID");
  }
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
          pid_t w = reap_child(&status, 0);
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
  /* log_fd stays open in init so restarts append to the same log. */
  pid_t adastra_pid = -1;
  start_adastra(adastra_argv, 5, log_fd, profile, &adastra_pid);
  uint64_t adastra_started_us = now_us();
  int quick_exits = 0;
  std::printf("init: adastra ready; reaping\n");

  /* Pid 1: reap orphans forever, restarting AdAstra when it dies.
   * Autostarted getty is restarted by Capcom while AdAstra is up. */
  for (;;) {
    int status = 0;
    pid_t pid = reap_child(&status, 0);
    if (pid < 0) {
      if (errno == EINTR) {
        continue;
      }
      sleep(1);
      continue;
    }
    if (pid != adastra_pid) {
      continue; /* An adopted orphan; reaped above. */
    }

    uint64_t runtime_us = now_us() - adastra_started_us;
    if (runtime_us < 10ull * 1000 * 1000) {
      quick_exits++;
    } else {
      quick_exits = 0;
    }
    int delay_secs = 1;
    for (int i = 0; i < quick_exits && delay_secs < 60; i++) {
      delay_secs *= 2;
    }
    if (WIFEXITED(status)) {
      std::printf("init: AdAstra exited with status %d after %llus; "
                  "restarting in %ds\n",
                  WEXITSTATUS(status),
                  static_cast<unsigned long long>(runtime_us / 1000000),
                  delay_secs);
    } else if (WIFSIGNALED(status)) {
      std::printf("init: AdAstra died from signal %d after %llus; "
                  "restarting in %ds\n",
                  WTERMSIG(status),
                  static_cast<unsigned long long>(runtime_us / 1000000),
                  delay_secs);
    } else {
      /* Stopped but not dead: kill and reap it so the restart below
       * never runs two AdAstras. */
      std::printf("init: AdAstra stopped (status 0x%x) after %llus; "
                  "restarting in %ds\n",
                  status,
                  static_cast<unsigned long long>(runtime_us / 1000000),
                  delay_secs);
      kill(pid, SIGKILL);
      int stop_status = 0;
      while (waitpid(pid, &stop_status, 0) < 0 && errno == EINTR) {
      }
    }
    stop_leftover_services(pid);
    sleep_reaping(delay_secs);
    start_adastra(adastra_argv, 5, log_fd, profile, &adastra_pid);
    adastra_started_us = now_us();
    std::printf("init: adastra ready; reaping\n");
  }
}
