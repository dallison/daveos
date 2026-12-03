/*
 * Concurrent virtio-blk reads. /bin/davecc is read-only, so block contents
 * are stable. The main thread reads reference blocks serially and hashes
 * them. Then BS_WORKERS CLONE_THREAD workers re-read random reference blocks
 * at the same time and compare hashes. Reference blocks outnumber the ext4
 * block cache, so most reads go to the device: workers queue on the driver
 * lock while one request is in flight, and each waiter is woken by the
 * completion interrupt.
 *
 * max_inflight counts workers inside a read at once. It is approximate: the
 * counter is shared without atomics. DaveOS has no pread64, so each read is
 * lseek + read on the worker's own fd (a shared fd would share one offset).
 */
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <syscall.h>
#include <unistd.h>

#define BS_NR_openat 56
#define BS_NR_close 57
#define BS_NR_read 63
#define BS_NR_lseek 62
#define BS_NR_exit 93
#define BS_NR_nanosleep 101
#define BS_NR_getcpu 168
#define BS_NR_clone 220

#define BS_AT_FDCWD (-100)
#define BS_O_RDONLY 0
#define BS_SEEK_END 2

#define BS_CLONE_VM 0x100
#define BS_CLONE_FS 0x200
#define BS_CLONE_FILES 0x400
#define BS_CLONE_SIGHAND 0x800
#define BS_CLONE_THREAD 0x10000
#define BS_CLONE_SYSVSEM 0x40000
#define BS_THREAD_FLAGS                                                \
  (BS_CLONE_VM | BS_CLONE_FS | BS_CLONE_FILES | BS_CLONE_SIGHAND |     \
   BS_CLONE_THREAD | BS_CLONE_SYSVSEM)

#define BS_BLOCK 4096
/* Ext4 caches 128 blocks, so 512 spread reference blocks mostly miss. */
#define BS_REF 512
#define BS_WORKERS 4
#define BS_ITERS 128
#define BS_STACK 65536
/* 20 s total at 10 ms per poll; a hang shows up as a timeout. */
#define BS_POLLS 2000

static int g_fd = -1;
static const char* g_path = "/bin/davecc";
static long ref_off[BS_REF];
static uint64_t ref_hash[BS_REF];
static unsigned char ref_buf[BS_BLOCK];

static volatile int w_done[BS_WORKERS];
static volatile unsigned w_errors[BS_WORKERS];
static volatile unsigned w_reads[BS_WORKERS];
static volatile unsigned w_cpus[BS_WORKERS];
/* First error per worker: bytes returned, reference index, and whether the
 * data was short (1) or had the wrong hash (2). */
static volatile long w_err_n[BS_WORKERS];
static volatile int w_err_idx[BS_WORKERS];
static volatile int w_err_kind[BS_WORKERS];
static uint64_t w_err_hash[BS_WORKERS];
static volatile int inflight;
static volatile int max_inflight;
static unsigned char w_buf[BS_WORKERS][BS_BLOCK];

static int fail(int code) {
  printf("blkstress FAIL %d\n", code);
  _exit(code);
  return code;
}

static void sleep_ms(long ms) {
  struct {
    long sec;
    long nsec;
  } ts;
  ts.sec = ms / 1000;
  ts.nsec = (ms % 1000) * 1000000L;
  (void)syscall(BS_NR_nanosleep, (long)&ts, 0L);
}

/* Read one block at |off| with lseek + read. Returns bytes read or -1. */
static long read_block(int fd, unsigned char* buf, long off) {
  if (syscall(BS_NR_lseek, (long)fd, off, 0L) != off) {
    return -1;
  }
  return syscall(BS_NR_read, (long)fd, (long)buf, (long)BS_BLOCK);
}

static uint64_t hash_block(const unsigned char* p) {
  uint64_t h = 1469598103934665603ull;
  for (long i = 0; i < BS_BLOCK; i++) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

static void __attribute__((noinline, noreturn)) worker(int id) {
  unsigned x = 2654435761u * (unsigned)(id + 1);
  unsigned cpu_bits = 0;
  long wfd = syscall(BS_NR_openat, (long)BS_AT_FDCWD, (long)g_path,
                     (long)BS_O_RDONLY, 0L);
  for (int i = 0; wfd >= 0 && i < BS_ITERS; i++) {
    x = x * 1103515245u + 12345u;
    int r = (int)((x >> 8) % BS_REF);
    unsigned cpu = 0;
    unsigned node = 0;
    if (syscall(BS_NR_getcpu, (long)&cpu, (long)&node, 0L) == 0 && cpu < 32) {
      cpu_bits |= 1u << cpu;
    }
    inflight++;
    if (inflight > max_inflight) {
      max_inflight = inflight;
    }
    long n = read_block((int)wfd, w_buf[id], ref_off[r]);
    inflight--;
    if (n != BS_BLOCK || hash_block(w_buf[id]) != ref_hash[r]) {
      if (w_errors[id] == 0) {
        w_err_n[id] = n;
        w_err_idx[id] = r;
        w_err_kind[id] = n != BS_BLOCK ? 1 : 2;
        w_err_hash[id] = hash_block(w_buf[id]);
      }
      w_errors[id]++;
    }
    w_reads[id]++;
  }
  if (wfd < 0) {
    w_errors[id]++;
  } else {
    (void)syscall(BS_NR_close, wfd);
  }
  w_cpus[id] = cpu_bits;
  w_done[id] = 1;
  syscall(BS_NR_exit, 0);
  for (;;) {
  }
}

/* One start function per worker: the child keeps the constant id and never
 * reads a parent stack slot after clone (see smp_demo.c). */
#define BS_START(N)                                                        \
  static long __attribute__((noinline)) start##N(char* stack_top) {        \
    long r = syscall(BS_NR_clone, (long)BS_THREAD_FLAGS, (long)stack_top,  \
                     0L, 0L, 0L);                                          \
    if (r == 0) {                                                          \
      worker(N);                                                           \
    }                                                                      \
    return r;                                                              \
  }
BS_START(0)
BS_START(1)
BS_START(2)
BS_START(3)

int main(void) {
  /* The DaveCC binary is 5.9 MB on the rootfs and is read-only. */
  long fd = syscall(BS_NR_openat, (long)BS_AT_FDCWD, (long)"/bin/davecc",
                    (long)BS_O_RDONLY, 0L);
  if (fd < 0) {
    printf("blkstress: open /bin/davecc returned %ld\n", fd);
    return fail(1);
  }
  g_fd = (int)fd;
  long size = syscall(BS_NR_lseek, (long)g_fd, 0L, (long)BS_SEEK_END);
  long stride = (size / BS_REF) & ~((long)BS_BLOCK - 1);
  if (stride < BS_BLOCK || (BS_REF - 1) * stride + BS_BLOCK > size) {
    return fail(2);
  }

  /* Reference blocks, spread across the file, read serially. Each is read
   * twice so an unstable read is caught before the workers start. */
  for (int r = 0; r < BS_REF; r++) {
    ref_off[r] = (long)r * stride;
    long n = read_block(g_fd, ref_buf, ref_off[r]);
    if (n != BS_BLOCK) {
      printf("blkstress: ref %d read returned %ld\n", r, n);
      return fail(3);
    }
    uint64_t h1 = hash_block(ref_buf);
    n = read_block(g_fd, ref_buf, ref_off[r]);
    if (n != BS_BLOCK || hash_block(ref_buf) != h1) {
      return fail(4);
    }
    ref_hash[r] = h1;
  }

  char* s[BS_WORKERS];
  for (int i = 0; i < BS_WORKERS; i++) {
    s[i] = mmap(NULL, BS_STACK, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s[i] == MAP_FAILED) {
      return fail(5);
    }
  }
  long rc[BS_WORKERS];
  rc[0] = start0(s[0] + BS_STACK);
  rc[1] = start1(s[1] + BS_STACK);
  rc[2] = start2(s[2] + BS_STACK);
  rc[3] = start3(s[3] + BS_STACK);
  for (int i = 0; i < BS_WORKERS; i++) {
    if (rc[i] <= 0) {
      return fail(6);
    }
  }

  int all_done = 0;
  for (int p = 0; p < BS_POLLS && !all_done; p++) {
    all_done = 1;
    for (int i = 0; i < BS_WORKERS; i++) {
      if (w_done[i] == 0) {
        all_done = 0;
      }
    }
    if (!all_done) {
      sleep_ms(10);
    }
  }
  if (!all_done) {
    for (int i = 0; i < BS_WORKERS; i++) {
      printf("blkstress: worker %d done=%d reads=%u errors=%u\n", i, w_done[i],
             w_reads[i], w_errors[i]);
    }
    return fail(7);
  }

  unsigned errors = 0;
  unsigned reads = 0;
  unsigned cpus = 0;
  for (int i = 0; i < BS_WORKERS; i++) {
    errors += w_errors[i];
    reads += w_reads[i];
    cpus |= w_cpus[i];
  }
  if (errors != 0 || reads != (unsigned)(BS_WORKERS * BS_ITERS)) {
    printf("blkstress: reads=%u errors=%u\n", reads, errors);
    for (int i = 0; i < BS_WORKERS; i++) {
      if (w_errors[i] != 0) {
        int match = -1;
        for (int j = 0; j < BS_REF; j++) {
          if (ref_hash[j] == w_err_hash[i]) {
            match = j;
          }
        }
        printf("blkstress: worker %d first error kind=%d ref=%d n=%ld "
               "content_of_ref=%d\n",
               i, w_err_kind[i], w_err_idx[i], w_err_n[i], match);
      }
    }
    return fail(8);
  }
  printf("blkstress: ok workers=%d reads=%u cpus=0x%x max_inflight~%d\n",
         BS_WORKERS, reads, cpus, max_inflight);
  return 0;
}
