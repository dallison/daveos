#ifndef DAVEOS_SIGNAL_H_
#define DAVEOS_SIGNAL_H_

#include <stdint.h>

/*
 * DaveOS signal numbers (Linux-like values for asm demos).
 */
#define DAVEOS_NSIG 32

#define DAVEOS_SIGINT 2
#define DAVEOS_SIGKILL 9
#define DAVEOS_SIGUSR1 10
#define DAVEOS_SIGTERM 15
#define DAVEOS_SIGCHLD 17

#define DAVEOS_SIG_DFL 0ul
#define DAVEOS_SIG_IGN 1ul

/* Shell-style status when a process is killed by a signal. */
#define PROC_EXIT_SIGNAL(sig) (128 + (sig))

#define SIGFRAME_MAGIC 0xDA5EF12Eu

#define SIG_DELIVER_NONE 0
#define SIG_DELIVER_EXITED 1
#define SIG_DELIVER_HANDLED 2

/*
 * Pushed on the user stack when delivering a caught signal.
 * x30 is set to USER_SIGTRAMP_BASE (RX page with movz/svc) so a plain RET
 * from the handler enters sigreturn. |pad| keeps historical layout; the
 * trampoline is not executed from the stack.
 */
struct SigFrame {
  uint32_t pad[2];
  uint64_t x[31];
  uint64_t elr;
  uint64_t spsr;
  uint64_t usp;
  int32_t sig;
  uint32_t magic;
};

/* User-facing sa_handler-only action (sa_mask / sa_flags later). */
struct DaveSigaction {
  uint64_t sa_handler;
};

static inline int daveos_sig_valid(int sig) {
  return sig >= 1 && sig < DAVEOS_NSIG;
}

/* Default ignore (SIGCHLD). SIGKILL is never ignored. */
static inline int daveos_sig_default_ignore(int sig) {
  return sig == DAVEOS_SIGCHLD;
}

static inline int daveos_sig_is_handler(uint64_t h) {
  return h > DAVEOS_SIG_IGN;
}

#endif /* DAVEOS_SIGNAL_H_ */
