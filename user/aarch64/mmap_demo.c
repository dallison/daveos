/*
 * mmap/mprotect options (TODO 111): PROT_NONE, MAP_FIXED_NOREPLACE and
 * page-aligned address hints. A forked child touches a PROT_NONE page and
 * must die with SIGSEGV; the fork also checks that PROT_NONE survives copy.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEMO_PG 4096
#define DEMO_MAP_FIXED_NOREPLACE 0x100000

static int fail(int code) {
  printf("mmap FAIL %d\n", code);
  _exit(code);
  return code;
}

int main(void) {
  /* PROT_NONE mapping, then upgrade to RW and use it. */
  char* p = mmap(NULL, DEMO_PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    return fail(1);
  }
  if (mprotect(p, DEMO_PG, PROT_READ | PROT_WRITE) != 0) {
    return fail(2);
  }
  p[0] = 'a';
  if (p[0] != 'a') {
    return fail(3);
  }

  /* Back to PROT_NONE. A forked child that touches it dies with SIGSEGV. */
  if (mprotect(p, DEMO_PG, PROT_NONE) != 0) {
    return fail(4);
  }
  pid_t pid = fork();
  if (pid < 0) {
    return fail(5);
  }
  if (pid == 0) {
    volatile char c = p[0];
    (void)c;
    _exit(0); /* not reached */
  }
  int status = 0;
  if (waitpid(pid, &status, 0) != pid) {
    return fail(6);
  }
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV) {
    return fail(7);
  }
  /* The parent's page kept its data and becomes readable again. */
  if (mprotect(p, DEMO_PG, PROT_READ | PROT_WRITE) != 0 || p[0] != 'a') {
    return fail(8);
  }

  /* Address hint: a free page-aligned hint in the mmap area is honored. */
  char* q = mmap(NULL, DEMO_PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (q == MAP_FAILED || munmap(q, DEMO_PG) != 0) {
    return fail(10);
  }
  char* h = mmap(q, DEMO_PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (h != q) {
    return fail(11);
  }

  /* An occupied hint (p is still mapped) falls back to another address. */
  char* o = mmap(p, DEMO_PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (o == MAP_FAILED || o == p) {
    return fail(12);
  }
  munmap(o, DEMO_PG);

  /* MAP_FIXED_NOREPLACE: EEXIST over h, exact placement once h is gone. */
  errno = 0;
  char* n = mmap(q, DEMO_PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | DEMO_MAP_FIXED_NOREPLACE, -1, 0);
  if (n != MAP_FAILED || errno != EEXIST) {
    return fail(13);
  }
  if (munmap(h, DEMO_PG) != 0) {
    return fail(14);
  }
  char* n2 = mmap(q, DEMO_PG, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | DEMO_MAP_FIXED_NOREPLACE, -1, 0);
  if (n2 != q) {
    return fail(15);
  }
  n2[0] = 'z';
  if (n2[0] != 'z') {
    return fail(16);
  }
  munmap(n2, DEMO_PG);
  munmap(p, DEMO_PG);

  /* Reserving virtual space must not allocate page tables for every page. */
  const size_t span = (size_t)1 << 40;
  char* arena = mmap(NULL, span, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (arena == MAP_FAILED) {
    return fail(17);
  }
  char* mid = arena + span / 2;
  char* collision = mmap(mid, DEMO_PG, PROT_READ,
                         MAP_PRIVATE | MAP_ANONYMOUS | DEMO_MAP_FIXED_NOREPLACE,
                         -1, 0);
  if (collision != MAP_FAILED || errno != EEXIST) {
    return fail(18);
  }
  if (mprotect(mid, DEMO_PG, PROT_READ | PROT_WRITE) || mid[0] != 0) {
    return fail(19);
  }
  mid[0] = 'm';
  if (mprotect(mid, DEMO_PG, PROT_NONE) ||
      mprotect(mid - DEMO_PG, 3 * DEMO_PG, PROT_READ) ||
      mid[-1] != 0 || mid[0] != 'm' || mid[DEMO_PG] != 0) {
    return fail(20);
  }
  if (munmap(arena, span) != 0) {
    return fail(21);
  }

  printf("mmap ok\n");
  return 0;
}
