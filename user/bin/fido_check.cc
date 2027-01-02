/* Publish through the native userland client and check Fido's terminal output. */
#include "user/lib/subspace/subspace.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>

namespace {

constexpr char kChannel[] = "/fido_probe";

bool check_pane() {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  char slave_name[32];
  winsize ws{};
  ws.ws_row = 50;
  ws.ws_col = 166;
  if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
      ptsname_r(master, slave_name, sizeof(slave_name)) != 0 ||
      ioctl(master, TIOCSWINSZ, &ws) < 0) {
    perror("fido FAIL PTY");
    if (master >= 0) {
      close(master);
    }
    return false;
  }
  pid_t pid = fork();
  if (pid < 0) {
    perror("fido FAIL fork");
    close(master);
    return false;
  }
  if (pid == 0) {
    close(master);
    if (setsid() < 0) {
      _exit(127);
    }
    int tty = open(slave_name, O_RDWR);
    if (tty < 0 || dup2(tty, 0) < 0 || dup2(tty, 1) < 0 || dup2(tty, 2) < 0) {
      _exit(127);
    }
    if (tty > 2) {
      close(tty);
    }
    (void)ioctl(0, TIOCSCTTY, 0);
    setenv("TERM", "ansi", 1);
    // Smoke boot does not start Flight Director.
    execl("/bin/fido", "fido", "--noflight", (char*)nullptr);
    _exit(127);
  }

  bool seen = false;
  std::string output;
  timespec begin{};
  clock_gettime(CLOCK_MONOTONIC, &begin);
  for (;;) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) {
      printf("fido FAIL status %d\n", status);
      close(master);
      return false;
    }
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - begin.tv_sec) * 1000000000LL +
            now.tv_nsec - begin.tv_nsec >= 5000000000LL) {
      break;
    }
    pollfd ready{master, POLLIN, 0};
    if (poll(&ready, 1, 50) > 0 && (ready.revents & POLLIN) != 0) {
      char buf[1024];
      ssize_t n = read(master, buf, sizeof(buf));
      if (n > 0) {
        output.append(buf, static_cast<size_t>(n));
        if (output.find(kChannel) != std::string::npos) {
          seen = true;
          break;
        }
        if (output.size() > 8192) {
          output.erase(0, output.size() - 8192);
        }
      }
    }
  }
  kill(pid, SIGKILL);
  (void)waitpid(pid, nullptr, 0);
  close(master);
  if (!seen) {
    printf("fido output:\n%s\nfido FAIL Subspace channel did not appear\n",
           output.c_str());
    return false;
  }
  bool in_acs = false;
  bool saw_box = false;
  for (unsigned char c : output) {
    if (c == 0x0e) {
      in_acs = true;
    } else if (c == 0x0f) {
      in_acs = false;
    } else if (in_acs && (c == 'q' || c == 'x' || c == 'l' || c == 'k' ||
                          c == 'm' || c == 'j' || c == 'n' || c == 't' ||
                          c == 'u' || c == 'v' || c == 'w')) {
      saw_box = true;
    }
  }
  if (!saw_box) {
    printf("fido FAIL panel outlines are not ACS line drawing\n");
    return false;
  }
  return true;
}

}  // namespace

int main() {
  SubspaceClient client{};
  if (!subspace_client_init(&client, "fido-check")) {
    printf("fido FAIL Subspace init: %s\n", client.error);
    return 1;
  }
  SubspacePublisher pub{};
  if (!subspace_create_publisher(&client, kChannel, 4, 64, false, &pub)) {
    printf("fido FAIL Subspace publisher: %s\n", pub.error);
    subspace_client_close(&client);
    return 1;
  }
  constexpr char kMessage[] = "fido smoke";
  bool ok = subspace_publish(&pub, kMessage, sizeof(kMessage)) != 0;
  if (ok) {
    ok = check_pane();
  } else {
    printf("fido FAIL Subspace publish: %s\n", pub.error);
  }
  subspace_remove_publisher(&client, kChannel, pub.publisher_id, nullptr);
  subspace_publisher_close(&pub);
  subspace_client_close(&client);
  if (ok) {
    printf("fido ok: Subspace pane shows %s\n", kChannel);
  }
  return ok ? 0 : 1;
}
