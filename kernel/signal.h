#ifndef DAVEOS_SIGNAL_H_
#define DAVEOS_SIGNAL_H_

/*
 * DaveOS signal numbers (Linux-like values for asm demos).
 * Only a small default-disposition set is implemented so far.
 */
#define DAVEOS_NSIG 32

#define DAVEOS_SIGINT 2
#define DAVEOS_SIGKILL 9
#define DAVEOS_SIGUSR1 10
#define DAVEOS_SIGTERM 15
#define DAVEOS_SIGCHLD 17

/* Shell-style status when a process is killed by a signal. */
#define PROC_EXIT_SIGNAL(sig) (128 + (sig))

static inline int daveos_sig_valid(int sig) {
  return sig >= 1 && sig < DAVEOS_NSIG;
}

/* Default ignore (SIGCHLD). SIGKILL is never ignored. */
static inline int daveos_sig_default_ignore(int sig) {
  return sig == DAVEOS_SIGCHLD;
}

static inline int daveos_sig_fatal(int sig) {
  return daveos_sig_valid(sig) && !daveos_sig_default_ignore(sig);
}

#endif /* DAVEOS_SIGNAL_H_ */
