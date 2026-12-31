/*
 * ABI breadth smoke (TODO 111): getrandom, AT_RANDOM, statx, fcntl
 * F_GETFL/F_SETFL/F_DUPFD(_CLOEXEC), O_APPEND, ioctl FIONBIO/FIONREAD, and
 * the *at family (openat, mkdirat, renameat, ...) relative to a directory fd.
 *
 * O_NONBLOCK returning EAGAIN is covered by nonblock_demo.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <davecc_daveos_syscalls.h>

#define DEMO_FIONREAD 0x541B
#define DEMO_FIONBIO 0x5421
#define DEMO_AT_FDCWD (-100)
#define DEMO_AT_EMPTY_PATH 0x1000
#define DEMO_STATX_BASIC 0x7ffu
#define DEMO_S_IFMT 0170000
#define DEMO_S_IFREG 0100000

#ifndef SYS_getrandom
#define SYS_getrandom 278
#endif
#ifndef SYS_statx
#define SYS_statx 291
#endif

/* Linux struct statx, aarch64 generic layout. */
struct demo_statx_ts {
  int64_t tv_sec;
  uint32_t tv_nsec;
  int32_t reserved;
};

struct demo_statx {
  uint32_t stx_mask;
  uint32_t stx_blksize;
  uint64_t stx_attributes;
  uint32_t stx_nlink;
  uint32_t stx_uid;
  uint32_t stx_gid;
  uint16_t stx_mode;
  uint16_t spare0;
  uint64_t stx_ino;
  uint64_t stx_size;
  uint64_t stx_blocks;
  uint64_t stx_attributes_mask;
  struct demo_statx_ts stx_atime;
  struct demo_statx_ts stx_btime;
  struct demo_statx_ts stx_ctime;
  struct demo_statx_ts stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint32_t stx_dio_mem_align;
  uint32_t stx_dio_offset_align;
  uint64_t spare3[12];
};

static int fail(int code) {
  printf("abi FAIL %d\n", code);
  _exit(code);
  return code;
}

static int statx_path(const char* path, struct demo_statx* sx) {
  memset(sx, 0, sizeof(*sx));
  return (int)syscall(SYS_statx, DEMO_AT_FDCWD, path, 0, DEMO_STATX_BASIC, sx);
}

static int statx_fd(int fd, struct demo_statx* sx) {
  memset(sx, 0, sizeof(*sx));
  return (int)syscall(SYS_statx, fd, "", DEMO_AT_EMPTY_PATH, DEMO_STATX_BASIC,
                      sx);
}

int main(void) {
  /* getrandom: full-length reads, varying output, bad flags rejected. */
  unsigned char a[32];
  unsigned char b[32];
  if (syscall(SYS_getrandom, a, sizeof(a), 0) != (long)sizeof(a)) {
    return fail(1);
  }
  if (syscall(SYS_getrandom, b, sizeof(b), 0) != (long)sizeof(b)) {
    return fail(2);
  }
  if (memcmp(a, b, sizeof(a)) == 0) {
    return fail(3);
  }
  int all_zero = 1;
  for (size_t i = 0; i < sizeof(a); i++) {
    if (a[i] != 0) {
      all_zero = 0;
    }
  }
  if (all_zero) {
    return fail(4);
  }
  if (syscall(SYS_getrandom, a, 4, 0x80) >= 0) {
    return fail(5);
  }

  /* AT_RANDOM must come from the RNG, not the old fixed "DaveOSRN" bytes. */
  const unsigned char* ar = (const unsigned char*)getauxval(AT_RANDOM);
  if (ar == NULL) {
    return fail(6);
  }
  if (memcmp(ar, "DaveOSRN", 8) == 0) {
    return fail(7);
  }

  /* statx by path and by fd. */
  const char* path = "/tmp/abi_st";
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(10);
  }
  if (write(fd, "hello", 5) != 5) {
    return fail(11);
  }
  struct demo_statx sx;
  if (statx_path(path, &sx) != 0) {
    return fail(12);
  }
  if (sx.stx_size != 5) {
    return fail(13);
  }
  if ((sx.stx_mode & DEMO_S_IFMT) != DEMO_S_IFREG) {
    return fail(14);
  }
  if (statx_fd(fd, &sx) != 0 || sx.stx_size != 5) {
    return fail(15);
  }
  if (statx_path("/tmp/abi_missing", &sx) == 0) {
    return fail(16);
  }

  /* F_SETFL O_APPEND: writes land at end even after seeking to 0. */
  int fl = fcntl(fd, F_GETFL);
  if (fl < 0 || (fl & O_ACCMODE) != O_RDWR) {
    return fail(20);
  }
  if (fcntl(fd, F_SETFL, fl | O_APPEND) != 0) {
    return fail(21);
  }
  if ((fcntl(fd, F_GETFL) & O_APPEND) == 0) {
    return fail(22);
  }
  if (lseek(fd, 0, SEEK_SET) != 0) {
    return fail(23);
  }
  if (write(fd, "!!", 2) != 2) {
    return fail(24);
  }
  if (statx_fd(fd, &sx) != 0 || sx.stx_size != 7) {
    return fail(25);
  }
  close(fd);

  /* O_APPEND given at open time. */
  int afd = open(path, O_WRONLY | O_APPEND);
  if (afd < 0) {
    return fail(30);
  }
  if (write(afd, "?", 1) != 1) {
    return fail(31);
  }
  close(afd);
  if (statx_path(path, &sx) != 0 || sx.stx_size != 8) {
    return fail(32);
  }

  /* F_DUPFD / F_DUPFD_CLOEXEC: lowest fd >= arg; cloexec only on request;
   * the duplicate shares the open file's status flags. */
  int rfd = open(path, O_RDWR);
  if (rfd < 0) {
    return fail(40);
  }
  int d = fcntl(rfd, F_DUPFD, 10);
  if (d < 10) {
    return fail(41);
  }
  int dc = fcntl(rfd, F_DUPFD_CLOEXEC, 20);
  if (dc < 20) {
    return fail(42);
  }
  if ((fcntl(dc, F_GETFD) & FD_CLOEXEC) == 0) {
    return fail(43);
  }
  if ((fcntl(d, F_GETFD) & FD_CLOEXEC) != 0) {
    return fail(44);
  }
  if ((fcntl(d, F_GETFL) & O_APPEND) != 0) {
    return fail(45); /* rfd was opened without O_APPEND */
  }
  if (fcntl(rfd, F_SETFL, O_RDWR | O_APPEND) != 0) {
    return fail(46);
  }
  if ((fcntl(d, F_GETFL) & O_APPEND) == 0) {
    return fail(47);
  }
  close(d);
  close(dc);
  /* Bad descriptors are EBADF, including the pipe-specific syscall path.
   * A bad duplication minimum on an open descriptor is still EINVAL. */
  if (fcntl(d, F_GETFD) != -1 || errno != EBADF ||
      fcntl(-1, F_GETFL) != -1 || errno != EBADF ||
      fcntl(dc, F_GETPIPE_SZ) != -1 || errno != EBADF ||
      fcntl(dc, F_SETPIPE_SZ, 4096) != -1 || errno != EBADF) {
    return fail(48);
  }
  if (fcntl(rfd, F_DUPFD, -1) != -1 || errno != EINVAL) {
    return fail(49);
  }

  /* FIONREAD on a regular file: bytes left after the offset. */
  if (lseek(rfd, 3, SEEK_SET) != 3) {
    return fail(50);
  }
  int avail = -1;
  if (ioctl(rfd, DEMO_FIONREAD, &avail) != 0 || avail != 5) {
    return fail(51);
  }
  close(rfd);

  /* Pipes: FIONREAD counts buffered bytes; FIONBIO flips O_NONBLOCK. */
  int p[2];
  if (pipe(p) != 0) {
    return fail(60);
  }
  if (write(p[1], "abc", 3) != 3) {
    return fail(61);
  }
  avail = -1;
  if (ioctl(p[0], DEMO_FIONREAD, &avail) != 0 || avail != 3) {
    return fail(62);
  }
  char buf[8];
  if (read(p[0], buf, 3) != 3) {
    return fail(63);
  }
  avail = -1;
  if (ioctl(p[0], DEMO_FIONREAD, &avail) != 0 || avail != 0) {
    return fail(64);
  }
  int on = 1;
  if (ioctl(p[0], DEMO_FIONBIO, &on) != 0) {
    return fail(65);
  }
  if ((fcntl(p[0], F_GETFL) & O_NONBLOCK) == 0) {
    return fail(66);
  }
  on = 0;
  if (ioctl(p[0], DEMO_FIONBIO, &on) != 0) {
    return fail(67);
  }
  if ((fcntl(p[0], F_GETFL) & O_NONBLOCK) != 0) {
    return fail(68);
  }
  close(p[0]);
  close(p[1]);

  /* openat relative to a directory fd (TODO 111). */
  const char* dir = "/tmp/abi_dir";
  mkdir(dir, 0755); /* may already exist from an earlier run */
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  if (dfd < 0) {
    return fail(70);
  }
  int nfd = openat(dfd, "f", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (nfd < 0) {
    return fail(71);
  }
  if (write(nfd, "dir", 3) != 3) {
    return fail(72);
  }
  close(nfd);
  /* The file landed in the directory, so the absolute path finds it. */
  char rb[4] = {0};
  int vfd = open("/tmp/abi_dir/f", O_RDONLY);
  if (vfd < 0 || read(vfd, rb, 3) != 3 || memcmp(rb, "dir", 3) != 0) {
    return fail(73);
  }
  close(vfd);
  /* ".." from the directory reaches /tmp/abi_st. */
  int pfd = openat(dfd, "../abi_st", O_RDONLY);
  if (pfd < 0) {
    return fail(74);
  }
  close(pfd);
  if (openat(dfd, "missing", O_RDONLY) >= 0) {
    return fail(75);
  }
  /* An absolute name ignores the directory fd. */
  int xfd = openat(dfd, "/tmp/abi_st", O_RDONLY);
  if (xfd < 0) {
    return fail(76);
  }
  close(xfd);
  /* A non-directory base fails. */
  int ffd = open("/tmp/abi_st", O_RDONLY);
  if (ffd < 0 || openat(ffd, "f", O_RDONLY) >= 0) {
    return fail(77);
  }
  close(ffd);
  /* O_DIRECTORY on a regular file fails. */
  if (open("/tmp/abi_st", O_RDONLY | O_DIRECTORY) >= 0) {
    return fail(78);
  }
  /* AT_FDCWD still resolves absolute and cwd-relative names. */
  int cfd = openat(DEMO_AT_FDCWD, "/tmp/abi_dir/f", O_RDONLY);
  if (cfd < 0) {
    return fail(79);
  }
  close(cfd);

  /* The rest of the *at family resolves relative names from dfd. A
   * leftover sub directory from an earlier run is acceptable. */
  if (syscall(SYS_mkdirat, dfd, "sub", 0755) != 0 &&
      statx_path("/tmp/abi_dir/sub", &sx) != 0) {
    return fail(80);
  }
  if (statx_path("/tmp/abi_dir/sub", &sx) != 0) {
    return fail(81);
  }
  if (syscall(SYS_fchmodat, dfd, "f", 0600, 0) != 0 ||
      statx_path("/tmp/abi_dir/f", &sx) != 0 ||
      (sx.stx_mode & 0777) != 0600) {
    return fail(82);
  }
  if (syscall(SYS_renameat, dfd, "f", dfd, "g") != 0 ||
      statx_path("/tmp/abi_dir/f", &sx) == 0 ||
      statx_path("/tmp/abi_dir/g", &sx) != 0) {
    return fail(83);
  }
  if (syscall(SYS_linkat, dfd, "g", dfd, "h", 0) != 0 ||
      statx_path("/tmp/abi_dir/h", &sx) != 0) {
    return fail(84);
  }
  /* The symlink target is stored as given, so it reads back as "g". */
  if (syscall(SYS_symlinkat, "g", dfd, "s") != 0) {
    return fail(85);
  }
  char lb[8] = {0};
  if (syscall(SYS_readlinkat, dfd, "s", lb, sizeof(lb)) != 1 ||
      lb[0] != 'g') {
    return fail(86);
  }
  /* Two relative names with different directory fds: renameat moves "g"
   * from dfd to dfd2, and linkat links it back into dfd as "back". */
  (void)mkdir("/tmp/abi_dir2", 0755);
  int dfd2 = open("/tmp/abi_dir2", O_RDONLY | O_DIRECTORY);
  if (dfd2 < 0) {
    return fail(87);
  }
  if (syscall(SYS_renameat, dfd, "g", dfd2, "g2") != 0 ||
      statx_path("/tmp/abi_dir/g", &sx) == 0 ||
      statx_path("/tmp/abi_dir2/g2", &sx) != 0) {
    return fail(90);
  }
  if (syscall(SYS_linkat, dfd2, "g2", dfd, "back", 0) != 0 ||
      statx_path("/tmp/abi_dir/back", &sx) != 0) {
    return fail(91);
  }
  /* A bad directory fd fails. */
  if (syscall(SYS_mkdirat, 999, "x", 0755) >= 0) {
    return fail(88);
  }
  if (syscall(SYS_unlinkat, dfd, "s", 0) != 0 ||
      syscall(SYS_unlinkat, dfd, "h", 0) != 0 ||
      syscall(SYS_unlinkat, dfd, "back", 0) != 0 ||
      syscall(SYS_unlinkat, dfd2, "g2", 0) != 0 ||
      statx_path("/tmp/abi_dir/g", &sx) == 0) {
    return fail(89);
  }
  (void)syscall(SYS_unlinkat, dfd, "sub", 0x200); /* AT_REMOVEDIR, best effort */
  (void)syscall(SYS_unlinkat, DEMO_AT_FDCWD, "/tmp/abi_dir2", 0x200);
  close(dfd2);
  close(dfd);
  unlink("/tmp/abi_dir/f");
  rmdir(dir);

  unlink(path);

  /* Zero-copy pipe buffer: compose in a subspace slot, then publish it. */
  int zb[2];
  if (pipe(zb) != 0) {
    return fail(150);
  }
  uint64_t zcap = 0;
  long zaddr = syscall(DAVEOS_SYS_PIPE_BUF, zb[1], (long)0, (long)&zcap);
  if (zaddr <= 0 || zcap < 4) {
    return fail(151);
  }
  memset((void*)(uintptr_t)zaddr, 'm', 4);
  if (write(zb[1], (void*)(uintptr_t)zaddr, 4) != 4) {
    return fail(152);
  }
  char zgot[4];
  if (read(zb[0], zgot, 4) != 4 || memcmp(zgot, "mmmm", 4) != 0) {
    return fail(153);
  }
  /* A different address is copied into a slot and still arrives. */
  if (write(zb[1], "abc", 3) != 3 || read(zb[0], zgot, 3) != 3 ||
      memcmp(zgot, "abc", 3) != 0) {
    return fail(154);
  }
  if (fcntl(zb[1], F_SETFL, O_NONBLOCK) != 0) {
    return fail(155);
  }
  /* Short writes pack into the open slot, so the pipe fills by capacity
   * rather than one slot per write. Keep going until a nonblocking write
   * cannot proceed. */
  int filled = 0;
  char chunk[4096];
  memset(chunk, 'z', sizeof chunk);
  for (;;) {
    ssize_t n = write(zb[1], chunk, sizeof chunk);
    if (n <= 0) {
      break;
    }
    filled += (int)n;
    if (filled > 4 * 1024 * 1024) {
      break;
    }
  }
  if (filled < 1 || errno != EAGAIN) {
    return fail(156);
  }
  if (syscall(DAVEOS_SYS_PIPE_BUF, zb[1], (long)16, (long)0) != -EAGAIN) {
    return fail(157);
  }
  /* Blocking get waits until a reader frees capacity. Short writes pack
   * into one slot, so the child must consume the bytes the later publish
   * will occupy. */
  if (fcntl(zb[1], F_SETFL, 0) != 0) {
    return fail(158);
  }
  pid_t zkid = fork();
  if (zkid < 0) {
    return fail(159);
  }
  if (zkid == 0) {
    char room[8];
    if (read(zb[0], room, sizeof room) != (ssize_t)sizeof room) {
      _exit(1);
    }
    _exit(0);
  }
  zcap = 0;
  zaddr = syscall(DAVEOS_SYS_PIPE_BUF, zb[1], (long)8, (long)&zcap);
  if (zaddr <= 0 || zcap < 8) {
    return fail(160);
  }
  memcpy((void*)(uintptr_t)zaddr, "slotbuf!", 8);
  if (write(zb[1], (void*)(uintptr_t)zaddr, 8) != 8) {
    return fail(161);
  }
  int zst = 0;
  if (waitpid(zkid, &zst, 0) != zkid) {
    return fail(162);
  }
  /* The child consumed the bytes the slot publish occupies. */
  long zleft = filled - 8;
  while (zleft > 0) {
    char dump[64];
    size_t want = zleft < (long)sizeof(dump) ? (size_t)zleft : sizeof(dump);
    ssize_t n = read(zb[0], dump, want);
    if (n <= 0) {
      return fail(163);
    }
    zleft -= n;
  }
  char zrest[8];
  if (read(zb[0], zrest, 8) != 8 || memcmp(zrest, "slotbuf!", 8) != 0) {
    return fail(164);
  }
  close(zb[0]);
  close(zb[1]);

  printf("abi ok\n");
  return 0;
}
