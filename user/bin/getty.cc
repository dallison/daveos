/*
 * /sbin/getty — supervise console login sessions.
 *
 * Stays alive as the supervised process (so AdAstra does not treat logout or
 * a failed login as a crash). For each session, forks a child that starts a
 * new session, opens the console as its controlling TTY, and execs login.
 *
 * Usage: getty [device] [login-prog]
 * Defaults: /dev/console  /sbin/login
 */
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
  const char* device = "/dev/console";
  const char* login = "/sbin/login";
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '\0') {
    device = argv[1];
  }
  if (argc >= 3 && argv[2] != nullptr && argv[2][0] != '\0') {
    login = argv[2];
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
    /* Avoid a tight spin if the device or login binary is missing. */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
      sleep(1);
    }
  }
}
