/*
 * /bin/getty — open a console, claim it as the controlling TTY, exec a shell.
 *
 * Usage: getty [device] [shell]
 * Defaults: /dev/console  /bin/sh
 */
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
  const char* device = "/dev/console";
  const char* shell = "/bin/sh";
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '\0') {
    device = argv[1];
  }
  if (argc >= 3 && argv[2] != nullptr && argv[2][0] != '\0') {
    shell = argv[2];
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

  char* shell_argv[] = {const_cast<char*>(shell), nullptr};
  execv(shell, shell_argv);
  std::printf("getty: exec %s failed\n", shell);
  return 1;
}
