/* Start fido on an 80x40 console and confirm it stays up. */
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

int main() {
  winsize ws{};
  ws.ws_row = 40;
  ws.ws_col = 80;
  if (ioctl(0, TIOCSWINSZ, &ws) < 0) {
    printf("fido FAIL winsize\n");
    return 1;
  }
  pid_t pid = fork();
  if (pid < 0) {
    printf("fido FAIL fork\n");
    return 1;
  }
  if (pid == 0) {
    execl("/bin/fido", "fido", (char*)nullptr);
    printf("fido FAIL exec\n");
    _exit(1);
  }
  for (int i = 0; i < 20; i++) {
    int status = 0;
    pid_t done = waitpid(pid, &status, WNOHANG);
    if (done == pid) {
      printf("fido FAIL status %d\n", status);
      return 1;
    }
    usleep(100000);
  }
  kill(pid, SIGKILL);
  (void)waitpid(pid, nullptr, 0);
  printf("fido ok\n");
  return 0;
}
