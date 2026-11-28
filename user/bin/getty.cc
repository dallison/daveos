/*
 * /bin/getty — open a console, claim it as the controlling TTY, exec login.
 *
 * Usage: getty [device] [login-prog]
 * Defaults: /dev/console  /bin/login
 */
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
  const char* device = "/dev/console";
  const char* login = "/bin/login";
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '\0') {
    device = argv[1];
  }
  if (argc >= 3 && argv[2] != nullptr && argv[2][0] != '\0') {
    login = argv[2];
  }

  if (setsid() < 0) {
    /* Already a session leader is unusual for a fresh getty; continue. */
  }

  int fd = open(device, O_RDWR);
  if (fd < 0) {
    std::printf("getty: open %s failed\n", device);
    return 1;
  }

  if (dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
      dup2(fd, STDERR_FILENO) < 0) {
    std::printf("getty: dup2 failed\n");
    return 1;
  }
  if (fd > STDERR_FILENO) {
    close(fd);
  }

  /* Make the console the controlling TTY if open did not already. */
  (void)ioctl(STDIN_FILENO, TIOCSCTTY, 0);

  char* login_argv[] = {const_cast<char*>(login), nullptr};
  execv(login, login_argv);
  std::printf("getty: exec %s failed\n", login);
  return 1;
}
