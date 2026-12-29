/* Linux process clone with a separate stack, shared mm and optional fs. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#define SELF "/bin/demo/vfork_demo"
#define BASE (CLONE_VM | CLONE_VFORK | SIGCHLD)
#define OBSERVED (BASE | CLONE_FS | CLONE_SETTLS)
_Static_assert(OBSERVED == 541457, "AArch64 clone flags");

static char child_stack[65536] __attribute__((aligned(16)));
static volatile int completed;
static volatile long mapping;
static int saved_fd;
static int use_fdinfo;
static char read_fd[16];
static char* exec_args[] = {SELF, "after-exec", read_fd, NULL};
static char* exec_env[] = {NULL};

static int reap(pid_t pid) {
  int st;
  pid_t r;
  do {
    r = waitpid(pid, &st, 0);
  } while (r < 0 && errno == EINTR);
  return r == pid && WIFEXITED(st) ? WEXITSTATUS(st) : 90;
}

/* No libc TLS or return through the calling stack: the observed clone
 * explicitly installs TPIDR_EL0 = 0. */
static void __attribute__((noreturn)) child_exit(int code) {
  syscall(SYS_exit, code);
  for (;;) {}
}

static void __attribute__((noreturn, noinline)) sandbox_child(void) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  if (use_fdinfo && tp != 0) child_exit(11);
  if (syscall(SYS_close, saved_fd) || syscall(SYS_umask, 0077) != 0022)
    child_exit(12);
  mapping = syscall(SYS_mmap, 0L, 4096L, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1L, 0L);
  if (mapping <= 0) child_exit(13);
  *(volatile int*)mapping = 123;
  const char* dir = use_fdinfo ? "/proc/self/fdinfo" : "/proc/self/fd";
  if (syscall(SYS_chroot, dir) || syscall(SYS_chdir, "/")) child_exit(14);
  /* A failed exec cannot release the parent. */
  if (syscall(SYS_execve, SELF, exec_args, exec_env) >= 0) child_exit(15);
  syscall(SYS_sched_yield);
  completed = 1;
  child_exit(0);
}

static int sandbox(int info) {
  use_fdinfo = info;
  umask(0022);
  saved_fd = open("/etc/passwd", O_RDONLY);
  if (saved_fd < 0) return 16;
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", saved_fd);
  int meta = open(path, O_RDONLY);
  char text[80] = {0};
  if (meta < 0 || read(meta, text, sizeof(text) - 1) <= 0 ||
      !strstr(text, "pos:") || !strstr(text, "flags:") || close(meta))
    return 17;

  long flags = info ? OBSERVED : BASE | CLONE_FS | CLONE_SYSVSEM;
  long pid = syscall(SYS_clone, flags, child_stack + sizeof(child_stack),
                     0L, 0L, 0L);
  if (pid == 0) sandbox_child();
  if (pid < 0) return 18;
  int at_return = completed;
  int code = reap(pid);
  if (code) return code;
  if (!at_return || mapping <= 0 || *(int*)mapping != 123 ||
      mprotect((void*)mapping, 4096, PROT_READ) ||
      munmap((void*)mapping, 4096)) return 19;
  /* The descriptor table was copied, not shared. The child's root, cwd
   * and creation mask, by contrast, are now ours. */
  if (read(saved_fd, text, 1) != 1 || close(saved_fd) || umask(0022) != 0077)
    return 20;
  if (syscall(SYS_faccessat, AT_FDCWD, "/", F_OK, 0L) == 0 ||
      access("/", F_OK) == 0 || open("/", O_RDONLY) >= 0 ||
      open("/etc/passwd", O_RDONLY) >= 0 || open("etc/passwd", O_RDONLY) >= 0 ||
      open("../../etc/passwd", O_RDONLY) >= 0 ||
      open("/../proc/self/fd", O_RDONLY) >= 0) return 21;
  return 0;
}

static void __attribute__((noreturn, noinline)) exec_child(void) {
  if (syscall(SYS_chdir, "/tmp")) child_exit(30);
  completed = 2;
  syscall(SYS_execve, SELF, exec_args, exec_env);
  child_exit(31);
}

static int check_exec(int share_fs) {
  int fds[2];
  if (pipe(fds)) return 32;
  completed = 0;
  snprintf(read_fd, sizeof(read_fd), "%d", fds[0]);
  long pid = syscall(SYS_clone, BASE | share_fs, child_stack + sizeof(child_stack),
                     0L, 0L, 0L);
  if (pid == 0) exec_child();
  if (pid < 0 || completed != 2) return 33;
  /* The new image needs our byte to finish, so waiting until exit would
   * time out. Change cwd back after clone returns: a copied-back cwd
   * instead of a shared fs would leave the new image in /tmp. */
  char cwd[64];
  if (!getcwd(cwd, sizeof(cwd)) || strcmp(cwd, share_fs ? "/tmp" : "/") ||
      chdir("/") || write(fds[1], share_fs ? "s" : "p", 1) != 1) return 34;
  close(fds[0]);
  close(fds[1]);
  return reap(pid);
}

int main(int argc, char** argv) {
  if (argc == 3 && !strcmp(argv[1], "after-exec")) {
    struct pollfd p = {atoi(argv[2]), POLLIN, 0};
    char c, cwd[64];
    if (completed || poll(&p, 1, 2000) != 1 || read(p.fd, &c, 1) != 1 ||
        !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, c == 's' ? "/" : "/tmp"))
      return 35;
    return 0;
  }
  if (chdir("/")) return 1;
  for (int info = 1; info >= 0; --info) {
    pid_t pid = fork();
    if (pid == 0) _exit(sandbox(info));
    int code = pid < 0 ? 2 : reap(pid);
    if (code || completed || access("/etc/passwd", F_OK)) {
      printf("vfork sandbox FAIL %d\n", code);
      return 3;
    }
  }
  int code = check_exec(0);
  if (!code) code = check_exec(CLONE_FS);
  if (code) {
    printf("vfork exec FAIL %d\n", code);
    return 4;
  }
  printf("vfork ok\n");
  return 0;
}
