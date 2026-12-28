#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * DaveOS signal numbers (Linux-like values for asm demos).
 *
 * Signal masks are POSIX/Linux style: bit (sig-1) represents signal sig, so a
 * single uint64_t covers signals 1..64. DAVEOS_NSIG is one past the last valid
 * signal (valid signals are 1..DAVEOS_NSIG-1).
 */
#define DAVEOS_NSIG 65

#define DAVEOS_SIGHUP 1
#define DAVEOS_SIGINT 2
#define DAVEOS_SIGQUIT 3
#define DAVEOS_SIGILL 4
#define DAVEOS_SIGTRAP 5
#define DAVEOS_SIGBUS 7
#define DAVEOS_SIGFPE 8
#define DAVEOS_SIGKILL 9
#define DAVEOS_SIGUSR1 10
#define DAVEOS_SIGSEGV 11
#define DAVEOS_SIGUSR2 12
#define DAVEOS_SIGALRM 14
#define DAVEOS_SIGTERM 15
#define DAVEOS_SIGCHLD 17
#define DAVEOS_SIGCONT 18
#define DAVEOS_SIGSTOP 19
#define DAVEOS_SIGTSTP 20
#define DAVEOS_SIGTTIN 21
#define DAVEOS_SIGTTOU 22
#define DAVEOS_SIGURG 23
#define DAVEOS_SIGXCPU 24
#define DAVEOS_SIGXFSZ 25
#define DAVEOS_SIGVTALRM 26
#define DAVEOS_SIGPROF 27
#define DAVEOS_SIGWINCH 28
#define DAVEOS_SIGIO 29
#define DAVEOS_SIGPOLL DAVEOS_SIGIO
#define DAVEOS_SIGPWR 30
/*
 * Realtime signals (SIGRTMIN..SIGRTMAX). Their default action is to terminate
 * the process; kill/sigqueue queue multiple instances rather than coalescing.
 */
#define DAVEOS_SIGRTMIN 32
#define DAVEOS_SIGRTMAX 64
/*
 * 31 is reserved for libc mq SIGEV_THREAD notify (MQ_NOTE_SIG) and 64 (the top
 * realtime signal) for libc timer SIGEV_THREAD notify (TIMER_NOTE_SIG). Neither
 * is exposed as SIGSYS.
 */

#define DAVEOS_SIG_DFL UINT64_C(0)
#define DAVEOS_SIG_IGN UINT64_C(1)

/* sa_flags: Linux AArch64 / glibc values so prebuilt binaries match. */
#define DAVEOS_SA_SIGINFO UINT32_C(0x4)
#define DAVEOS_SA_ONSTACK UINT32_C(0x08000000)
#define DAVEOS_SA_RESTART UINT32_C(0x10000000)
#define DAVEOS_SA_NODEFER UINT32_C(0x40000000)
#define DAVEOS_SA_RESETHAND UINT32_C(0x80000000)

/* sigaltstack ss_flags (Linux-compatible). */
#define DAVEOS_SS_ONSTACK 1
#define DAVEOS_SS_DISABLE 2
#define DAVEOS_SS_AUTODISARM 0x80000000u
#define DAVEOS_MINSIGSTKSZ 2048u

/* User ABI for sigaltstack (matches libc stack_t on aarch64). */
struct DaveOsStack {
  uintptr_t ss_sp;
  int32_t ss_flags;
  int32_t _pad;
  uint64_t ss_size;
};

/* rt_sigprocmask how */
#define DAVEOS_SIG_BLOCK 0
#define DAVEOS_SIG_UNBLOCK 1
#define DAVEOS_SIG_SETMASK 2

/*
 * waitpid(2) status in the Linux layout, which is what userland's
 * WIFEXITED/WEXITSTATUS/WIFSIGNALED/WTERMSIG decode. Stopped and continued
 * statuses are daveos_wait_stopped() and daveos_wait_continued() below.
 */
#define PROC_WAIT_EXITED(code) (((code) & 0xff) << 8)
#define PROC_WAIT_SIGNALED(sig) ((sig) & 0x7f)
/* Decoders for the layout above (same tests as WIFSIGNALED and friends). */
static inline int daveos_wait_signaled(int st) {
  return (st & 0x7f) != 0 && (st & 0x7f) != 0x7f;
}
static inline int daveos_wait_exit_code(int st) { return (st >> 8) & 0xff; }
static inline int daveos_wait_term_sig(int st) { return st & 0x7f; }

#define SIGFRAME_MAGIC 0xDA5EF12Eu

enum class SigDeliver : int {
  None = 0,
  Exited = 1,  /* process exited — caller must block_switch */
  Handled = 2, /* user handler armed — do not clobber x0 */
  Stopped = 3, /* SIGSTOP — caller must block_switch */
};

inline constexpr int SIG_DELIVER_NONE = static_cast<int>(SigDeliver::None);
inline constexpr int SIG_DELIVER_EXITED = static_cast<int>(SigDeliver::Exited);
inline constexpr int SIG_DELIVER_HANDLED = static_cast<int>(SigDeliver::Handled);
inline constexpr int SIG_DELIVER_STOPPED = static_cast<int>(SigDeliver::Stopped);

/*
 * Pushed on the user stack when delivering a caught signal.
 * x30 is set to USER_SIGTRAMP_BASE (RX page with movz/svc) so a plain RET
 * from the handler enters sigreturn.
 */
struct SigFrame {
  uint64_t old_mask;
  uint32_t sa_flags;
  uint32_t pad0_;
  uint64_t x[31];
  uint64_t elr;
  uint64_t spsr;
  uint64_t usp;
  int32_t sig;
  uint32_t magic;
  uint64_t pad1_; /* keep sizeof a multiple of 16 so the handler SP stays aligned */
};
static_assert(sizeof(SigFrame) % 16 == 0,
              "SigFrame must stay 16-byte sized for EL0 stack alignment");

/* User-facing sigset: glibc AArch64 is 128 bytes; word 0 is signals 1..64. */
struct DaveSigset {
  uint64_t bits[16];
};
static_assert(sizeof(DaveSigset) == 128, "DaveSigset must match glibc sigset_t");

/* Linux AArch64 glibc siginfo_t / ucontext_t, used for SA_SIGINFO delivery. */
struct DaveSiginfo {
  int32_t si_signo;
  int32_t si_errno;
  int32_t si_code;
  int32_t pad0_;
  uint64_t si_addr_or_pid;
  uint8_t pad1_[128 - 24];
};
static_assert(sizeof(DaveSiginfo) == 128, "DaveSiginfo must match glibc siginfo_t");

struct DaveMcontext {
  uint64_t fault_address;
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
  uint8_t reserved[4096] __attribute__((aligned(16)));
};

struct DaveUcontext {
  uint64_t uc_flags;
  uint64_t uc_link;
  DaveOsStack uc_stack;
  DaveSigset uc_sigmask;
  DaveMcontext uc_mcontext;
};
static_assert(__builtin_offsetof(DaveUcontext, uc_sigmask) == 40,
              "DaveUcontext.uc_sigmask must match glibc");
/* mcontext_t is 16-aligned, so glibc pads after the 128-byte sigmask. */
static_assert(__builtin_offsetof(DaveUcontext, uc_mcontext) == 176,
              "DaveUcontext.uc_mcontext must match glibc");
static_assert(__builtin_offsetof(DaveMcontext, regs) == 8,
              "DaveMcontext.regs must match glibc");
static_assert(__builtin_offsetof(DaveMcontext, sp) == 256,
              "DaveMcontext.sp must match glibc");
static_assert(__builtin_offsetof(DaveMcontext, pc) == 264,
              "DaveMcontext.pc must match glibc");

/* User-facing sigaction: glibc AArch64 layout, sa_flags at offset 136. */
struct DaveSigaction {
  uint64_t sa_handler;
  DaveSigset sa_mask;
  int32_t sa_flags;
  int32_t pad_;
  uint64_t sa_restorer;
};
static_assert(sizeof(DaveSigaction) == 152, "DaveSigaction size");
static_assert(__builtin_offsetof(DaveSigaction, sa_flags) == 136,
              "DaveSigaction.sa_flags must match glibc");

static inline constexpr int daveos_sig_valid(int sig) {
  return sig >= 1 && sig < DAVEOS_NSIG;
}

/* Cannot be caught, blocked, or ignored. */
static inline constexpr int daveos_sig_uncatchable(int sig) {
  return sig == DAVEOS_SIGKILL || sig == DAVEOS_SIGSTOP;
}

/* Default ignore. SIGCONT default is continue (handled specially). */
static inline constexpr int daveos_sig_default_ignore(int sig) {
  return sig == DAVEOS_SIGCHLD || sig == DAVEOS_SIGWINCH ||
         sig == DAVEOS_SIGURG || sig == DAVEOS_SIGIO || sig == DAVEOS_SIGPWR;
}

/* Default action is stop (job control). SIGSTOP is also uncatchable. */
static inline constexpr int daveos_sig_default_stop(int sig) {
  return sig == DAVEOS_SIGSTOP || sig == DAVEOS_SIGTSTP ||
         sig == DAVEOS_SIGTTIN || sig == DAVEOS_SIGTTOU;
}

/* waitpid status: stopped by |sig| (matches libc WIFSTOPPED / WSTOPSIG). */
static inline constexpr int daveos_wait_stopped(int sig) {
  return 0x7f | (sig << 8);
}

/*
 * waitpid status for a ptrace event stop (Linux layout):
 * WIFSTOPPED, WSTOPSIG==SIGTRAP, (status>>16)&0xff == event.
 */
static inline constexpr int daveos_wait_ptrace_event(int event) {
  return 0x7f | ((DAVEOS_SIGTRAP | (event << 8)) << 8);
}

/* waitpid status: continued (matches libc WIFCONTINUED). */
static inline constexpr int daveos_wait_continued(void) { return 0xffff; }

static inline constexpr int daveos_sig_is_handler(uint64_t h) {
  return h > DAVEOS_SIG_IGN;
}

/* Mask bit for signal |sig| (POSIX/Linux layout: bit sig-1 represents sig). */
static inline constexpr uint64_t daveos_sig_bit(int sig) {
  return UINT64_C(1) << static_cast<unsigned>(sig - 1);
}

/* Clear the uncatchable KILL/STOP bits from a blocked set. */
static inline constexpr uint64_t daveos_sig_mask_sanitize(uint64_t mask) {
  return mask & ~(daveos_sig_bit(DAVEOS_SIGKILL) | daveos_sig_bit(DAVEOS_SIGSTOP));
}

