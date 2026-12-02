/*
 * /sbin/init — pid 1. Starts AdAstra (stagezero, capcom, flight_director)
 * then reaps children. FlightDirector autostarts subsystems from /etc/flight
 * (network, telnetd, getty, …).
 */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

namespace {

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
            int log_fd = -1) {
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
    execv(path, argv);
    std::printf("init: exec %s failed\n", path);
    _exit(127);
  }
  return pid;
}

bool spawn_and_wait_notify(const char* path, char* const argv[],
                           int notify_slot, int log_fd) {
  int pfd[2] = {-1, -1};
  if (pipe(pfd) < 0) {
    std::printf("init: pipe failed for %s\n", path);
    return false;
  }
  char flag[32];
  std::snprintf(flag, sizeof(flag), "--notify_fd=%d", pfd[1]);
  /* argv[notify_slot] is reserved for the --notify_fd flag. */
  const_cast<char**>(argv)[notify_slot] = flag;

  pid_t pid = spawn(path, argv, pfd[0], log_fd);
  close(pfd[1]);
  if (pid < 0) {
    close(pfd[0]);
    return false;
  }

  uint64_t val = 0;
  ssize_t n = read(pfd[0], &val, sizeof(val));
  close(pfd[0]);
  if (n <= 0) {
    std::printf("init: %s exited before notifying readiness\n", path);
    return false;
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

  int log_fd = open("/var/log/adastra.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (log_fd < 0) {
    std::printf("init: open /var/log/adastra.log failed; logging to console\n");
  }

  std::printf("init: starting AdAstra (stagezero → capcom → flight_director)\n");

  /* AdAstra listens below 1024: StageZero 512, Capcom 513, Flight Director
   * 514 (the retired exec/login/shell ports). Keep etc/flight/computes in step. */
  char* stagezero_argv[] = {
      const_cast<char*>("/bin/stagezero"),
      const_cast<char*>("--port=512"),
      const_cast<char*>("--logdir=/var/log"),
      const_cast<char*>("--log_level=info"),
      nullptr, /* --notify_fd=... */
      nullptr,
  };
  std::printf("init: exec /bin/stagezero...\n");
  if (!spawn_and_wait_notify("/bin/stagezero", stagezero_argv, 4, log_fd)) {
    return 1;
  }

  char* capcom_argv[] = {
      const_cast<char*>("/bin/capcom"),
      const_cast<char*>("--port=513"),
      const_cast<char*>("--local_stagezero_port=512"),
      const_cast<char*>("--log_level=info"),
      nullptr, /* --notify_fd=... */
      nullptr,
  };
  std::printf("init: exec /bin/capcom...\n");
  if (!spawn_and_wait_notify("/bin/capcom", capcom_argv, 4, log_fd)) {
    return 1;
  }

  char* flight_argv[] = {
      const_cast<char*>("/bin/flight_director"),
      const_cast<char*>("--port=514"),
      const_cast<char*>("--capcom_port=513"),
      const_cast<char*>("--capcom_address=127.0.0.1"),
      const_cast<char*>("--config_root_dir=/etc/flight"),
      const_cast<char*>("--log_level=info"),
      nullptr,
  };
  std::printf("init: exec /bin/flight_director...\n");
  if (spawn("/bin/flight_director", flight_argv, -1, log_fd) < 0) {
    return 1;
  }
  if (log_fd >= 0) {
    close(log_fd);
  }
  std::printf("init: flight_director forked; reaping\n");

  /* Pid 1: reap orphans forever. Autostarted getty is restarted by Capcom. */
  for (;;) {
    int status = 0;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) {
      sleep(1);
    }
  }
}
