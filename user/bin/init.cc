/*
 * /bin/init — temporary shell-based pid 1 (to be replaced by adastra).
 *
 * Runs /etc/init.d/rcS via /bin/sh, then respawns it when the console
 * session ends so getty comes back after shell exit.
 */
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

namespace {

[[noreturn]] void run_rcs() {
  char* argv[] = {const_cast<char*>("/bin/sh"),
                  const_cast<char*>("/etc/init.d/rcS"), nullptr};
  execv(argv[0], argv);
  /* Fallback if the script or shell is missing. */
  char* getty_argv[] = {const_cast<char*>("/bin/getty"),
                        const_cast<char*>("/dev/console"), nullptr};
  execv(getty_argv[0], getty_argv);
  _exit(127);
}

}  // namespace

int main() {
  /* Pid 1 must not die on tty signals if a stray ^C reaches this group. */
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGQUIT, SIG_IGN);
  (void)signal(SIGTSTP, SIG_IGN);
  for (;;) {
    pid_t pid = fork();
    if (pid < 0) {
      return 1;
    }
    if (pid == 0) {
      run_rcs();
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
      return 1;
    }
    /* Respawn getty/session after the console shell exits. */
  }
}
