/*
 * Driver supervisor: drvd <class> <program>
 *
 * Reserves the class's device node, then runs the driver with a fresh
 * endpoint and restarts it when it exits. Closing the binding, including by
 * being killed, removes the device and revokes the driver's endpoint.
 */
#include "service_admin.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>

namespace {

namespace service = daveos::service;

/* Give up on a driver that fails this many times without staying up. */
constexpr int kMaxFastRestarts = 5;
constexpr time_t kStableSeconds = 10;
constexpr uid_t kDriverUid = 65534; /* nobody */

volatile sig_atomic_t g_stop;
volatile pid_t g_child;

/* The handler also ends the driver, so a signal that arrives just before
 * waitpid() still makes it return. */
void on_term(int) {
  g_stop = 1;
  if (g_child > 0) {
    kill(g_child, SIGTERM);
  }
}

time_t now_seconds() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

[[noreturn]] void run_driver(int endpoint, const char* program) {
  sigset_t none;
  sigemptyset(&none);
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  sigprocmask(SIG_SETMASK, &none, nullptr);
  if (endpoint == service::kEndpointFd) {
    fcntl(endpoint, F_SETFD, 0);
  } else if (dup2(endpoint, service::kEndpointFd) < 0) {
    _exit(126);
  }
  /* The binding and the original endpoint are close-on-exec. */
  if (setgid(kDriverUid) != 0 || setuid(kDriverUid) != 0) {
    _exit(126);
  }
  char* argv[] = {const_cast<char*>(program), nullptr};
  char* envp[] = {nullptr};
  execve(program, argv, envp);
  _exit(127);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 || strcmp(argv[1], "gpio") != 0) {
    fprintf(stderr, "usage: drvd gpio <program>\n");
    return 2;
  }
  int binding = service::bind(DAVEOS_SERVICE_CLASS_GPIO);
  if (binding < 0) {
    fprintf(stderr, "drvd: bind %s: %s\n", argv[1], strerror(errno));
    return 1;
  }

  struct sigaction sa{};
  sa.sa_handler = on_term;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigset_t term;
  sigset_t old;
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  sigaddset(&term, SIGINT);

  int fast = 0;
  while (g_stop == 0) {
    int endpoint = service::make_endpoint(binding);
    if (endpoint < 0) {
      fprintf(stderr, "drvd: endpoint: %s\n", strerror(errno));
      return 1;
    }
    const time_t started = now_seconds();
    /* Hold signals until the handler can see the child. */
    sigprocmask(SIG_BLOCK, &term, &old);
    pid_t child = g_stop != 0 ? -1 : fork();
    if (child == 0) {
      run_driver(endpoint, argv[2]);
    }
    g_child = child;
    sigprocmask(SIG_SETMASK, &old, nullptr);
    /* Only the driver may keep the endpoint: its exit is the final close. */
    close(endpoint);
    if (child < 0) {
      break;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    g_child = 0;
    if (g_stop != 0) {
      break;
    }
    fast = now_seconds() - started >= kStableSeconds ? 1 : fast + 1;
    fprintf(stderr, "drvd: %s ended, status 0x%x\n", argv[2], status);
    if (fast > kMaxFastRestarts) {
      fprintf(stderr, "drvd: %s keeps failing, giving up\n", argv[2]);
      return 1;
    }
    usleep(static_cast<useconds_t>(10000) << fast);
  }
  return 0;
}
