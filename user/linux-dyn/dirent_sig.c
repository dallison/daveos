#define _GNU_SOURCE
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t got_usr1;

static void on_usr1(int sig) {
  if (sig == SIGUSR1) {
    got_usr1 = 1;
  }
}

int main(void) {
  DIR* dir = opendir("/bin");
  if (dir == NULL) {
    return 1;
  }
  int saw_name = 0;
  struct dirent* ent;
  while ((ent = readdir(dir)) != NULL) {
    if (ent->d_name[0] != '\0') {
      saw_name = 1;
    }
  }
  closedir(dir);
  if (!saw_name) {
    return 2;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_usr1;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGUSR1, &sa, NULL) != 0) {
    return 3;
  }
  if (raise(SIGUSR1) != 0) {
    return 4;
  }
  if (!got_usr1) {
    return 5;
  }
  if (puts("linux dirent sig ok") < 0) {
    return 6;
  }
  return 0;
}
