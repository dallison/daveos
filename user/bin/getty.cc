/*
 * /sbin/getty — supervise console login sessions.
 *
 * Stays alive as the supervised process (so AdAstra does not treat logout or
 * a failed login as a crash). For each session, forks a child that starts a
 * new session, opens the console as its controlling TTY, and execs login.
 *
 * Usage: getty [-o|--once] [device] [login-prog]
 * Defaults: /dev/console  /sbin/login
 *
 * -o / --once: exit after one session (smoke harness). Also implied when
 * /proc/cmdline contains daveos.mode=smoke (kernel create_elf has empty argv).
 */
#include "adastra_notify.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {

bool cmdline_is_smoke() {
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd < 0) {
    return false;
  }
  char buf[512];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return false;
  }
  buf[n] = '\0';
  return std::strstr(buf, "daveos.mode=smoke") != nullptr;
}

volatile sig_atomic_t g_stop;
volatile pid_t g_child;

/* Take the login session down too, or its shell would go on reading the
 * console beside the one a new getty starts. */
void on_stop(int) {
  g_stop = 1;
  if (g_child > 0) {
    kill(g_child, SIGHUP);
    kill(g_child, SIGCONT);
  }
}

}  // namespace

int main(int argc, char** argv) {
  const char* device = "/dev/console";
  const char* login = "/sbin/login";
  bool once = cmdline_is_smoke();
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (argv[i] == nullptr || argv[i][0] == '\0') {
      continue;
    }
    if (std::strcmp(argv[i], "-o") == 0 ||
        std::strcmp(argv[i], "--once") == 0) {
      once = true;
      continue;
    }
    if (positional == 0) {
      device = argv[i];
    } else if (positional == 1) {
      login = argv[i];
    }
    positional++;
  }

  struct sigaction sa{};
  sa.sa_handler = on_stop;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigset_t stop;
  sigset_t old;
  sigemptyset(&stop);
  sigaddset(&stop, SIGTERM);
  sigaddset(&stop, SIGINT);

  while (g_stop == 0) {
    /* Hold signals until the handler can see the child. */
    sigprocmask(SIG_BLOCK, &stop, &old);
    pid_t child = g_stop != 0 ? -1 : fork();
    if (child != 0) {
      g_child = child;
      sigprocmask(SIG_SETMASK, &old, nullptr);
    }
    if (child < 0) {
      if (g_stop == 0) {
        sleep(1);
      }
      continue;
    }
    if (child == 0) {
      signal(SIGTERM, SIG_DFL);
      signal(SIGINT, SIG_DFL);
      sigprocmask(SIG_SETMASK, &old, nullptr);
      (void)setsid();

      int fd = open(device, O_RDWR);
      if (fd < 0) {
        _exit(127);
      }
      if (dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
          dup2(fd, STDERR_FILENO) < 0) {
        _exit(127);
      }
      if (fd > STDERR_FILENO) {
        close(fd);
      }

      /* Make the console the controlling TTY if open did not already. */
      (void)ioctl(STDIN_FILENO, TIOCSCTTY, 0);
      adastra_notify_ready();

      char* login_argv[] = {const_cast<char*>(login), nullptr};
      execv(login, login_argv);
      std::printf("getty: exec %s failed\n", login);
      _exit(127);
    }

    // Only the first console session owns the startup handshake.
    const bool starting = adastra_notify_fd() >= 0;
    adastra_notify_discard();
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
      if (errno != EINTR) {
        break;
      }
    }
    g_child = 0;
    if (g_stop != 0) {
      break;
    }
    if (once) {
      if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
      }
      return 1;
    }
    /* Avoid a tight spin if the device or login binary is missing. */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
      // A local retry after failed console setup would no longer have the
      // notify pipe. Let StageZero restart getty with a fresh one.
      if (starting) return 127;
      sleep(1);
    }
  }
  return 0;
}
