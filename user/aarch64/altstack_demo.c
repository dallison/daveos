/*
 * Smoke: sigaltstack + SA_ONSTACK delivers the handler on the alt stack.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char g_alt[SIGSTKSZ];
static volatile uintptr_t g_handler_sp;
static volatile int g_caught;

static void on_usr1(int sig) {
  (void)sig;
  uintptr_t sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  g_handler_sp = sp;
  g_caught = 1;
}

static int fail(int code) {
  char buf[24];
  int n = 0;
  buf[n++] = 'f';
  buf[n++] = 'a';
  buf[n++] = 'i';
  buf[n++] = 'l';
  buf[n++] = ' ';
  if (code >= 10) {
    buf[n++] = (char)('0' + (code / 10) % 10);
  }
  buf[n++] = (char)('0' + code % 10);
  buf[n++] = '\n';
  (void)write(1, buf, (size_t)n);
  return code;
}

int main(void) {
  stack_t ss;
  memset(&ss, 0, sizeof(ss));
  ss.ss_sp = g_alt;
  ss.ss_size = sizeof(g_alt);
  if (sigaltstack(&ss, NULL) != 0) {
    return fail(1);
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_usr1;
  sa.sa_flags = SA_ONSTACK;
  if (sigaction(SIGUSR1, &sa, NULL) != 0) {
    return fail(2);
  }

  if (kill(getpid(), SIGUSR1) != 0) {
    return fail(3);
  }
  /* Delivery happens on syscall return from kill. */
  if (!g_caught) {
    return fail(4);
  }

  uintptr_t lo = (uintptr_t)g_alt;
  uintptr_t hi = lo + sizeof(g_alt);
  if (g_handler_sp < lo || g_handler_sp >= hi) {
    return fail(5);
  }

  stack_t cur;
  memset(&cur, 0, sizeof(cur));
  if (sigaltstack(NULL, &cur) != 0) {
    return fail(6);
  }
  if (cur.ss_sp != g_alt || cur.ss_size != sizeof(g_alt)) {
    return fail(7);
  }

  const char ok[] = "altstack ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(8);
  }
  return 0;
}
