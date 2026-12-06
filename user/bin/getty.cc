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
#include <fcntl.h>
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

  for (;;) {
    pid_t child = fork();
    if (child < 0) {
      sleep(1);
      continue;
    }
    if (child == 0) {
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

      char* login_argv[] = {const_cast<char*>(login), nullptr};
      execv(login, login_argv);
      std::printf("getty: exec %s failed\n", login);
      _exit(127);
    }

    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
      if (errno != EINTR) {
        break;
      }
    }
    if (once) {
      if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
      }
      return 1;
    }
    /* Avoid a tight spin if the device or login binary is missing. */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
      sleep(1);
    }
  }
}
