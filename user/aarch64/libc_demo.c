/*
 * C userland smoke test: libcdaveos + ramfs create/mkdir/chdir/readdir.
 * FS helpers call guest syscalls directly (avoid posix_fs / malloc opendir).
 */
#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#ifndef PR_SET_CHILD_SUBREAPER
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#endif

struct GuestDirEntry {
  uint32_t type;
  uint32_t reserved;
  char name[1024];
};

static int fail(int code) {
  _exit(code);
  return code;
}

/* Parent pid from /proc/PID/stat. Returns -1 if the pid does not exist. */
static int proc_ppid(pid_t pid, int* ppid_out) {
  char path[40] = "/proc/";
  size_t len = 6;
  char digits[12];
  int nd = 0;
  unsigned v = (unsigned)pid;
  do {
    digits[nd++] = (char)('0' + v % 10);
    v /= 10;
  } while (v != 0);
  while (nd > 0) {
    path[len++] = digits[--nd];
  }
  const char suffix[] = "/stat";
  memcpy(path + len, suffix, sizeof(suffix));
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return -1;
  }
  char buf[512];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return -1;
  }
  buf[n] = '\0';
  /* Format: "pid (comm) S ppid ...". comm may contain spaces, so skip to ')'. */
  char* rp = strrchr(buf, ')');
  if (rp == NULL || rp[1] != ' ' || rp[2] == '\0' || rp[3] != ' ') {
    return -1;
  }
  char* q = rp + 4; /* ") S ppid": skip ')', ' ', state, ' ' */
  if (*q < '0' || *q > '9') {
    return -1;
  }
  int v2 = 0;
  while (*q >= '0' && *q <= '9') {
    v2 = v2 * 10 + (*q - '0');
    q++;
  }
  *ppid_out = v2;
  return 0;
}

static int mkdir_path(const char* path) {
  return syscall(SYS_mkdirat, AT_FDCWD, path, 0755) < 0 ? -1 : 0;
}

static int unlink_path(const char* path) {
  return syscall(SYS_unlinkat, AT_FDCWD, path, 0) < 0 ? -1 : 0;
}

static int chdir_path(const char* path) {
  return syscall(SYS_chdir, path) < 0 ? -1 : 0;
}

static int getcwd_path(char* buf, size_t n) {
  return syscall(SYS_getcwd, buf, n) < 0 ? -1 : 0;
}

static int opendir_path(const char* path) {
  long fd = syscall(SYS_FS_OPEN_DIRECTORY, path);
  return fd < 0 ? -1 : (int)fd;
}

static int readdir_fd(int fd, struct GuestDirEntry* entry) {
  long r = syscall(SYS_FS_READ_DIRECTORY, fd, entry);
  if (r < 0) {
    return -1;
  }
  return (int)r;
}

static int closedir_fd(int fd) {
  return syscall(SYS_FS_CLOSE_DIRECTORY, fd) < 0 ? -1 : 0;
}

static int rename_path(const char* from, const char* to) {
  return syscall(SYS_renameat, AT_FDCWD, from, AT_FDCWD, to) < 0 ? -1 : 0;
}

struct GuestStatus {
  uint64_t device;
  uint64_t inode;
  uint64_t size;
  uint64_t hard_link_count;
  int64_t access_time_ns;
  int64_t modification_time_ns;
  int64_t status_change_time_ns;
  uint32_t mode;
  uint32_t reserved;
};

static int status_path(const char* path, struct GuestStatus* st) {
  return syscall(SYS_FS_STATUS, path, 1, st) < 0 ? -1 : 0;
}

static int lstatus_path(const char* path, struct GuestStatus* st) {
  return syscall(SYS_FS_STATUS, path, 0, st) < 0 ? -1 : 0;
}

static int status_fd(int fd, struct GuestStatus* st) {
  return syscall(SYS_FS_DESCRIPTOR_STATUS, fd, st) < 0 ? -1 : 0;
}

static int symlink_path(const char* target, const char* link) {
  return syscall(SYS_symlinkat, target, AT_FDCWD, link) < 0 ? -1 : 0;
}

static int readlink_path(const char* path, char* buf, size_t n) {
  long r = syscall(SYS_readlinkat, AT_FDCWD, path, buf, n);
  return r < 0 ? -1 : (int)r;
}

static int hardlink_path(const char* target, const char* link) {
  return syscall(SYS_linkat, AT_FDCWD, target, AT_FDCWD, link, 0) < 0 ? -1
                                                                      : 0;
}

static int chmod_path(const char* path, unsigned mode) {
  return syscall(SYS_fchmodat, AT_FDCWD, path, mode, 0) < 0 ? -1 : 0;
}

static int set_mtime_path(const char* path, int64_t ns) {
  return syscall(SYS_FS_SET_MODIFICATION_TIME, path, &ns) < 0 ? -1 : 0;
}

int main(void) {
  const char hello[] = "libc ok\n";
  if (write(1, hello, sizeof(hello) - 1) != (ssize_t)(sizeof(hello) - 1)) {
    return fail(1);
  }

  const char path[] = "scratch";
  const char payload[] = "fs write\n";
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(2);
  }
  if (write(fd, payload, sizeof(payload) - 1) !=
      (ssize_t)(sizeof(payload) - 1)) {
    return fail(3);
  }
  if (close(fd) != 0) {
    return fail(4);
  }

  fd = open(path, O_RDONLY);
  if (fd < 0) {
    return fail(5);
  }
  char buf[32];
  memset(buf, 0, sizeof(buf));
  ssize_t n = read(fd, buf, sizeof(buf));
  if (n != (ssize_t)(sizeof(payload) - 1)) {
    return fail(6);
  }
  if (memcmp(buf, payload, (size_t)n) != 0) {
    return fail(7);
  }
  if (close(fd) != 0) {
    return fail(8);
  }

  const char creat_ok[] = "fs creat ok\n";
  if (write(1, creat_ok, sizeof(creat_ok) - 1) !=
      (ssize_t)(sizeof(creat_ok) - 1)) {
    return fail(9);
  }

  /* /tmp exists from VFS boot (sockets); exercise mkdir on /workdir. */
  if (mkdir_path("/workdir") != 0) {
    return fail(10);
  }
  if (chdir_path("/workdir") != 0) {
    return fail(11);
  }
  char cwd[64];
  memset(cwd, 0, sizeof(cwd));
  if (getcwd_path(cwd, sizeof(cwd)) != 0) {
    return fail(12);
  }
  if (strcmp(cwd, "/workdir") != 0) {
    return fail(13);
  }

  const char nested[] = "note";
  const char note[] = "dir ok\n";
  fd = open(nested, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(14);
  }
  if (write(fd, note, sizeof(note) - 1) != (ssize_t)(sizeof(note) - 1)) {
    return fail(15);
  }
  if (close(fd) != 0) {
    return fail(16);
  }

  int dirfd = opendir_path(".");
  if (dirfd < 0) {
    return fail(17);
  }
  int saw_note = 0;
  for (;;) {
    struct GuestDirEntry ent;
    memset(&ent, 0, sizeof(ent));
    int r = readdir_fd(dirfd, &ent);
    if (r < 0) {
      return fail(18);
    }
    if (r == 0) {
      break;
    }
    if (strcmp(ent.name, "note") == 0) {
      saw_note = 1;
    }
  }
  if (closedir_fd(dirfd) != 0) {
    return fail(19);
  }
  if (!saw_note) {
    return fail(20);
  }

  if (unlink_path("note") != 0) {
    return fail(21);
  }
  if (chdir_path("/") != 0) {
    return fail(22);
  }
  if (rmdir("/workdir") != 0) {
    return fail(23);
  }

  const char dir_ok[] = "fs dir ok\n";
  if (write(1, dir_ok, sizeof(dir_ok) - 1) != (ssize_t)(sizeof(dir_ok) - 1)) {
    return fail(24);
  }

  /* rename + stat / fstat */
  fd = open("oldname", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(25);
  }
  const char renamed_payload[] = "renamed\n";
  if (write(fd, renamed_payload, sizeof(renamed_payload) - 1) !=
      (ssize_t)(sizeof(renamed_payload) - 1)) {
    return fail(26);
  }
  if (close(fd) != 0) {
    return fail(27);
  }
  if (rename_path("oldname", "newname") != 0) {
    return fail(28);
  }
  if (open("oldname", O_RDONLY) >= 0) {
    return fail(29);
  }
  fd = open("newname", O_RDONLY);
  if (fd < 0) {
    return fail(30);
  }
  struct GuestStatus st;
  memset(&st, 0, sizeof(st));
  if (status_fd(fd, &st) != 0) {
    return fail(31);
  }
  if ((st.mode & 0170000u) != 0100000u || st.size != sizeof(renamed_payload) - 1) {
    return fail(32);
  }
  if (close(fd) != 0) {
    return fail(33);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("newname", &st) != 0) {
    return fail(34);
  }
  if ((st.mode & 0170000u) != 0100000u || st.size != sizeof(renamed_payload) - 1) {
    return fail(35);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("/", &st) != 0 || (st.mode & 0170000u) != 0040000u) {
    return fail(36);
  }
  if (unlink_path("newname") != 0) {
    return fail(37);
  }

  const char rename_ok[] = "fs rename ok\n";
  if (write(1, rename_ok, sizeof(rename_ok) - 1) !=
      (ssize_t)(sizeof(rename_ok) - 1)) {
    return fail(38);
  }

  /* symlink + readlink + follow */
  fd = open("realfile", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(39);
  }
  const char link_payload[] = "via link\n";
  if (write(fd, link_payload, sizeof(link_payload) - 1) !=
      (ssize_t)(sizeof(link_payload) - 1)) {
    return fail(40);
  }
  if (close(fd) != 0) {
    return fail(41);
  }
  if (symlink_path("realfile", "thelink") != 0) {
    return fail(42);
  }
  char lbuf[64];
  memset(lbuf, 0, sizeof(lbuf));
  int ln = readlink_path("thelink", lbuf, sizeof(lbuf));
  if (ln != 8 || strcmp(lbuf, "realfile") != 0) {
    return fail(43);
  }
  {
    char* target = realpath("realfile", NULL);
    char* link = realpath("thelink", NULL);
    int same = target && link && strcmp(target, link) == 0;
    free(link);
    free(target);
    if (!same) return fail(243);
  }
  memset(&st, 0, sizeof(st));
  if (lstatus_path("thelink", &st) != 0 || (st.mode & 0170000u) != 0120000u) {
    return fail(44);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("thelink", &st) != 0 || (st.mode & 0170000u) != 0100000u ||
      st.size != sizeof(link_payload) - 1) {
    return fail(45);
  }
  fd = open("thelink", O_RDONLY);
  if (fd < 0) {
    return fail(46);
  }
  memset(buf, 0, sizeof(buf));
  n = read(fd, buf, sizeof(buf));
  if (n != (ssize_t)(sizeof(link_payload) - 1) ||
      memcmp(buf, link_payload, (size_t)n) != 0) {
    return fail(47);
  }
  if (close(fd) != 0) {
    return fail(48);
  }
  if (unlink_path("thelink") != 0 || unlink_path("realfile") != 0) {
    return fail(49);
  }

  const char symlink_ok[] = "fs symlink ok\n";
  if (write(1, symlink_ok, sizeof(symlink_ok) - 1) !=
      (ssize_t)(sizeof(symlink_ok) - 1)) {
    return fail(50);
  }

  /* hard link + chmod + mtime */
  fd = open("hl_a", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(51);
  }
  const char hl_payload[] = "shared\n";
  if (write(fd, hl_payload, sizeof(hl_payload) - 1) !=
      (ssize_t)(sizeof(hl_payload) - 1)) {
    return fail(52);
  }
  if (close(fd) != 0) {
    return fail(53);
  }
  if (hardlink_path("hl_a", "hl_b") != 0) {
    return fail(54);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("hl_a", &st) != 0 || st.hard_link_count != 2) {
    return fail(55);
  }
  fd = open("hl_b", O_RDONLY);
  if (fd < 0) {
    return fail(56);
  }
  memset(buf, 0, sizeof(buf));
  n = read(fd, buf, sizeof(buf));
  if (n != (ssize_t)(sizeof(hl_payload) - 1) ||
      memcmp(buf, hl_payload, (size_t)n) != 0) {
    return fail(57);
  }
  if (close(fd) != 0) {
    return fail(58);
  }
  if (chmod_path("hl_a", 0600) != 0) {
    return fail(59);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("hl_b", &st) != 0 || (st.mode & 0777u) != 0600u) {
    return fail(60);
  }
  if (set_mtime_path("hl_a", 1234567890LL) != 0) {
    return fail(61);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("hl_b", &st) != 0 || st.modification_time_ns != 1234567890LL) {
    return fail(62);
  }
  if (unlink_path("hl_a") != 0) {
    return fail(63);
  }
  memset(&st, 0, sizeof(st));
  if (status_path("hl_b", &st) != 0 || st.hard_link_count != 1) {
    return fail(64);
  }
  if (unlink_path("hl_b") != 0) {
    return fail(65);
  }

  const char meta_ok[] = "fs meta ok\n";
  if (write(1, meta_ok, sizeof(meta_ok) - 1) != (ssize_t)(sizeof(meta_ok) - 1)) {
    return fail(66);
  }

  /* Scratch dir on the root volume (/ramdisk is only usable after mount). */
  const char* box = "/tmp/davebox";
  if (mkdir_path(box) != 0) {
    return fail(67);
  }
  {
    char note_path[64];
    char sub_path[64];
    char sub_note[64];
    char big_path[64];
    /* box is a short fixed prefix */
    strcpy(note_path, box);
    strcat(note_path, "/note");
    strcpy(sub_path, box);
    strcat(sub_path, "/sub");
    strcpy(sub_note, box);
    strcat(sub_note, "/sub/../note");
    strcpy(big_path, box);
    strcat(big_path, "/big");

    fd = open(note_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
      return fail(68);
    }
    const char disk_payload[] = "on disk\n";
    if (write(fd, disk_payload, sizeof(disk_payload) - 1) !=
        (ssize_t)(sizeof(disk_payload) - 1)) {
      return fail(69);
    }
    if (close(fd) != 0) {
      return fail(70);
    }
    fd = open(note_path, O_RDONLY);
    if (fd < 0) {
      return fail(71);
    }
    memset(buf, 0, sizeof(buf));
    n = read(fd, buf, sizeof(buf));
    if (n != (ssize_t)(sizeof(disk_payload) - 1) ||
        memcmp(buf, disk_payload, (size_t)n) != 0) {
      return fail(72);
    }
    if (close(fd) != 0) {
      return fail(73);
    }
    /* lseek: rewrite first byte, then read from offset 0 */
    fd = open(note_path, O_RDWR);
    if (fd < 0) {
      return fail(200);
    }
    if (lseek(fd, 0, SEEK_END) != (long)(sizeof(disk_payload) - 1) ||
        lseek(fd, 0, SEEK_SET) != 0 || write(fd, "O", 1) != 1 ||
        lseek(fd, 0, SEEK_SET) != 0) {
      return fail(201);
    }
    memset(buf, 0, sizeof(buf));
    n = read(fd, buf, sizeof(buf));
    if (n != (ssize_t)(sizeof(disk_payload) - 1) || buf[0] != 'O' ||
        memcmp(buf + 1, disk_payload + 1, (size_t)n - 1) != 0) {
      return fail(202);
    }
    if (close(fd) != 0) {
      return fail(203);
    }
    {
      char resolved[256];
      char* rp = realpath(note_path, resolved);
      if (rp != resolved || resolved[0] != '/' ||
          strstr(resolved, "/note") == NULL) {
        return fail(204);
      }
    }
    /* Restore original payload for later davefs path tests. */
    fd = open(note_path, O_WRONLY | O_TRUNC);
    if (fd < 0 ||
        write(fd, disk_payload, sizeof(disk_payload) - 1) !=
            (ssize_t)(sizeof(disk_payload) - 1) ||
        close(fd) != 0) {
      return fail(205);
    }
    memset(&st, 0, sizeof(st));
    if (status_path(note_path, &st) != 0 ||
        (st.mode & 0170000u) != 0100000u ||
        st.size != sizeof(disk_payload) - 1) {
      return fail(74);
    }
    /* ".." via davefs parent_ino (absolute and relative) */
    if (mkdir_path(sub_path) != 0) {
      return fail(75);
    }
    fd = open(sub_note, O_RDONLY);
    if (fd < 0) {
      return fail(76);
    }
    memset(buf, 0, sizeof(buf));
    n = read(fd, buf, sizeof(buf));
    if (n != (ssize_t)(sizeof(disk_payload) - 1) ||
        memcmp(buf, disk_payload, (size_t)n) != 0) {
      return fail(77);
    }
    if (close(fd) != 0) {
      return fail(78);
    }
    if (chdir_path(sub_path) != 0) {
      return fail(79);
    }
    fd = open("../note", O_RDONLY);
    if (fd < 0) {
      return fail(80);
    }
    memset(buf, 0, sizeof(buf));
    n = read(fd, buf, sizeof(buf));
    if (n != (ssize_t)(sizeof(disk_payload) - 1) ||
        memcmp(buf, disk_payload, (size_t)n) != 0) {
      return fail(81);
    }
    if (close(fd) != 0) {
      return fail(82);
    }
    if (chdir_path("/") != 0) {
      return fail(83);
    }
    if (rmdir(sub_path) != 0) {
      return fail(84);
    }

    /* file larger than 10 direct blocks (forces single-indirect) */
    fd = open(big_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
      return fail(85);
    }
    {
      char block[512];
      memset(block, 'Z', sizeof(block));
      for (int i = 0; i < 12; i++) {
        if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) {
          return fail(86);
        }
      }
    }
    if (close(fd) != 0) {
      return fail(87);
    }
    fd = open(big_path, O_RDONLY);
    if (fd < 0) {
      return fail(88);
    }
    {
      char block[512];
      for (int i = 0; i < 11; i++) {
        if (read(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) {
          return fail(89);
        }
      }
      memset(block, 0, sizeof(block));
      if (read(fd, block, sizeof(block)) != (ssize_t)sizeof(block) ||
          block[0] != 'Z' || block[511] != 'Z') {
        return fail(90);
      }
    }
    if (close(fd) != 0) {
      return fail(91);
    }

    /* MAP_PRIVATE file-backed mmap */
    fd = open(note_path, O_RDONLY);
    if (fd < 0) {
      return fail(92);
    }
    {
      void* p = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
      if (p == MAP_FAILED) {
        return fail(93);
      }
      if (memcmp(p, disk_payload, sizeof(disk_payload) - 1) != 0) {
        return fail(94);
      }
      if (munmap(p, 4096) != 0) {
        return fail(95);
      }
    }
    if (close(fd) != 0) {
      return fail(96);
    }

    if (unlink_path(note_path) != 0 || unlink_path(big_path) != 0 ||
        rmdir(box) != 0) {
      return fail(97);
    }
  }

  const char disk_ok[] = "fs disk ok\n";
  if (write(1, disk_ok, sizeof(disk_ok) - 1) != (ssize_t)(sizeof(disk_ok) - 1)) {
    return fail(98);
  }

  /* AF_UNIX SOCK_STREAM pathname + peer credentials */
  {
    const char sock_path[] = "/tmp/uds.sock";
    unlink_path(sock_path);
    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
      return fail(99);
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, sizeof(sock_path));
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
      return fail(100);
    }
    if (listen(listen_fd, 1) != 0) {
      return fail(101);
    }
    pid_t child = fork();
    if (child < 0) {
      return fail(102);
    }
    if (child == 0) {
      int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
      if (cfd < 0) {
        _exit(1);
      }
      if (connect(cfd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        _exit(2);
      }
      const char hello[] = "uds-hi";
      if (write(cfd, hello, sizeof(hello) - 1) != (ssize_t)(sizeof(hello) - 1)) {
        _exit(3);
      }
      struct ucred cred;
      socklen_t clen = sizeof(cred);
      memset(&cred, 0, sizeof(cred));
      if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
          cred.pid == 0) {
        _exit(4);
      }
      close(cfd);
      _exit(0);
    }
    int afd = accept(listen_fd, 0, 0);
    if (afd < 0) {
      return fail(103);
    }
    char ubuf[16];
    memset(ubuf, 0, sizeof(ubuf));
    n = read(afd, ubuf, sizeof(ubuf));
    if (n != 6 || memcmp(ubuf, "uds-hi", 6) != 0) {
      return fail(104);
    }
    struct ucred peer;
    socklen_t plen = sizeof(peer);
    memset(&peer, 0, sizeof(peer));
    if (getsockopt(afd, SOL_SOCKET, SO_PEERCRED, &peer, &plen) != 0 ||
        peer.pid == 0) {
      return fail(105);
    }
    close(afd);
    close(listen_fd);
    int wst = 0;
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
      return fail(106);
    }
    unlink_path(sock_path);
  }

  /* socketpair + abstract stream + connected dgram */
  {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
      return fail(107);
    }
    const char pair_msg[] = "pair";
    if (write(sv[0], pair_msg, 4) != 4) {
      return fail(108);
    }
    char pbuf[8];
    memset(pbuf, 0, sizeof(pbuf));
    if (read(sv[1], pbuf, sizeof(pbuf)) != 4 || memcmp(pbuf, pair_msg, 4) != 0) {
      return fail(109);
    }
    close(sv[0]);
    close(sv[1]);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) {
      return fail(110);
    }
    struct sockaddr_un abs_addr;
    memset(&abs_addr, 0, sizeof(abs_addr));
    abs_addr.sun_family = AF_UNIX;
    abs_addr.sun_path[0] = '\0';
    memcpy(abs_addr.sun_path + 1, "daveabs", 7);
    socklen_t abs_len = (socklen_t)(sizeof(sa_family_t) + 1 + 7);
    if (bind(lfd, (struct sockaddr*)&abs_addr, abs_len) != 0 ||
        listen(lfd, 1) != 0) {
      return fail(111);
    }
    pid_t achild = fork();
    if (achild < 0) {
      return fail(112);
    }
    if (achild == 0) {
      int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
      if (cfd < 0 ||
          connect(cfd, (struct sockaddr*)&abs_addr, abs_len) != 0) {
        _exit(1);
      }
      if (write(cfd, "ab", 2) != 2) {
        _exit(2);
      }
      close(cfd);
      _exit(0);
    }
    int aafd = accept(lfd, 0, 0);
    if (aafd < 0) {
      return fail(113);
    }
    char abuf[4];
    memset(abuf, 0, sizeof(abuf));
    if (read(aafd, abuf, sizeof(abuf)) != 2 || memcmp(abuf, "ab", 2) != 0) {
      return fail(114);
    }
    close(aafd);
    close(lfd);
    int ast = 0;
    if (waitpid(achild, &ast, 0) != achild || !WIFEXITED(ast) || WEXITSTATUS(ast) != 0) {
      return fail(115);
    }

    int dsv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, dsv) != 0) {
      return fail(116);
    }
    if (write(dsv[0], "dg", 2) != 2) {
      return fail(117);
    }
    char dbuf[4];
    memset(dbuf, 0, sizeof(dbuf));
    if (read(dsv[1], dbuf, sizeof(dbuf)) != 2 || memcmp(dbuf, "dg", 2) != 0) {
      return fail(118);
    }
    close(dsv[0]);
    close(dsv[1]);
  }

  const char uds_ok[] = "uds ok\n";
  if (write(1, uds_ok, sizeof(uds_ok) - 1) != (ssize_t)(sizeof(uds_ok) - 1)) {
    return fail(119);
  }

  /* dup / dup2 */
  {
    int pfd[2];
    if (pipe(pfd) != 0) {
      return fail(120);
    }
    int d = dup(pfd[1]);
    if (d < 0 || d == pfd[1]) {
      return fail(121);
    }
    if (write(d, "Z", 1) != 1) {
      return fail(122);
    }
    char c = 0;
    if (read(pfd[0], &c, 1) != 1 || c != 'Z') {
      return fail(123);
    }
    if (dup2(pfd[0], 9) != 9) {
      return fail(124);
    }
    if (write(pfd[1], "Y", 1) != 1) {
      return fail(125);
    }
    c = 0;
    if (read(9, &c, 1) != 1 || c != 'Y') {
      return fail(126);
    }
    close(d);
    close(9);
    close(pfd[0]);
    close(pfd[1]);
  }
  const char dup_ok[] = "dup ok\n";
  if (write(1, dup_ok, sizeof(dup_ok) - 1) != (ssize_t)(sizeof(dup_ok) - 1)) {
    return fail(127);
  }

  /* Exec ELF from /bin (davefs-seeded UserImages). */
  {
    pid_t child = fork();
    if (child < 0) {
      return fail(129);
    }
    if (child == 0) {
      execl("/bin/bye", "bye", (char*)0);
      _exit(99);
    }
    int wst = 0;
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 42) {
      return fail(130);
    }
  }

  /* argv reaches the new image (argtest exits with argc). */
  {
    pid_t child = fork();
    if (child < 0) {
      return fail(131);
    }
    if (child == 0) {
      execl("/bin/argtest", "argtest", "one", "two", (char*)0);
      _exit(99);
    }
    int wst = 0;
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 3) {
      return fail(132);
    }
  }

  /* execvp PATH search */
  {
    char* env[] = {(char*)"PATH=/bin", 0};
    pid_t child = fork();
    if (child < 0) {
      return fail(133);
    }
    if (child == 0) {
      execle("/bin/argtest", "argtest", "x", (char*)0, env);
      _exit(99);
    }
    int wst = 0;
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 2) {
      return fail(134);
    }
  }

  const char exec_ok[] = "exec ok\n";
  if (write(1, exec_ok, sizeof(exec_ok) - 1) != (ssize_t)(sizeof(exec_ok) - 1)) {
    return fail(135);
  }

  /* posix_spawn + file_actions (dup2 stdout onto a pipe). */
  {
    int pfd[2];
    pid_t child = 0;
    posix_spawn_file_actions_t fa;
    char* argv[] = {(char*)"argtest", (char*)"one", (char*)"two", 0};
    char buf[8];
    ssize_t nr;
    int wst = 0;
    if (pipe(pfd) != 0) {
      return fail(136);
    }
    if (posix_spawn_file_actions_init(&fa) != 0) {
      return fail(137);
    }
    if (posix_spawn_file_actions_adddup2(&fa, pfd[1], 1) != 0 ||
        posix_spawn_file_actions_addclose(&fa, pfd[0]) != 0 ||
        posix_spawn_file_actions_addclose(&fa, pfd[1]) != 0) {
      return fail(138);
    }
    if (posix_spawn(&child, "/bin/argtest", &fa, 0, argv, environ) != 0) {
      return fail(139);
    }
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    nr = read(pfd[0], buf, sizeof(buf));
    close(pfd[0]);
    (void)nr; /* argtest may write nothing; status is the check */
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 3) {
      return fail(145);
    }
  }
  {
    pid_t child = 0;
    char* argv[] = {(char*)"argtest", (char*)"x", 0};
    char* env[] = {(char*)"PATH=/bin", 0};
    int wst = 0;
    if (posix_spawnp(&child, "argtest", 0, 0, argv, env) != 0) {
      return fail(146);
    }
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 2) {
      return fail(147);
    }
  }
  {
    const char spawn_ok[] = "spawn ok\n";
    if (write(1, spawn_ok, sizeof(spawn_ok) - 1) !=
        (ssize_t)(sizeof(spawn_ok) - 1)) {
      return fail(148);
    }
  }

  /* RLIMIT_NOFILE soft limit blocks new fds above the cap. */
  {
    struct rlimit lim;
    if (getrlimit(RLIMIT_NOFILE, &lim) != 0 || lim.rlim_cur < 8 ||
        lim.rlim_max < lim.rlim_cur) {
      return fail(140);
    }
    for (int fd = 3; fd < 64; fd++) {
      close(fd);
    }
    if (open("/tmp/rlimt", O_CREAT | O_RDWR, 0644) < 0) {
      return fail(141);
    }
    close(3);
    struct rlimit low = {.rlim_cur = 4, .rlim_max = lim.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &low) != 0) {
      return fail(142);
    }
    /* stdio 0..2 open; soft=4 allows fd 3 only. */
    int a = open("/tmp/rlimt", O_RDONLY);
    int b = open("/tmp/rlimt", O_RDONLY);
    if (a != 3 || b >= 0) {
      return fail(143);
    }
    close(a);
    struct rlimit rest = {.rlim_cur = lim.rlim_cur, .rlim_max = lim.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &rest) != 0) {
      return fail(144);
    }
    struct rlimit np;
    if (getrlimit(RLIMIT_NPROC, &np) != 0 || np.rlim_cur == 0) {
      return fail(145);
    }
    void* ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ro == MAP_FAILED || getrlimit(RLIMIT_NPROC, ro) != -1 ||
        errno != EFAULT || munmap(ro, 4096) != 0) {
      return fail(149);
    }
  }
  const char rlimit_ok[] = "rlimit ok\n";
  if (write(1, rlimit_ok, sizeof(rlimit_ok) - 1) !=
      (ssize_t)(sizeof(rlimit_ok) - 1)) {
    return fail(146);
  }

  /* sysconf: PAGE_SIZE and a few other common queries. */
  {
    long psz = sysconf(_SC_PAGESIZE);
    long psz2 = sysconf(_SC_PAGE_SIZE);
    long clk = sysconf(_SC_CLK_TCK);
    long open_max = sysconf(_SC_OPEN_MAX);
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    long phys = sysconf(_SC_PHYS_PAGES);
    long av = sysconf(_SC_AVPHYS_PAGES);
    if (psz != 4096 || psz2 != 4096 || clk != 100 || open_max < 4 ||
        nproc != 1 || phys <= 0 || av <= 0 || av > phys) {
      return fail(150);
    }
    if (getpagesize() != 4096) {
      return fail(151);
    }
  }
  const char sysconf_ok[] = "sysconf ok\n";
  if (write(1, sysconf_ok, sizeof(sysconf_ok) - 1) !=
      (ssize_t)(sizeof(sysconf_ok) - 1)) {
    return fail(152);
  }

  /* /proc: meminfo, cpuinfo, self/status, self/fd. */
  {
    char buf[512];
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) {
      return fail(160);
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 16) {
      return fail(161);
    }
    buf[n] = '\0';
    if (strstr(buf, "MemTotal:") == NULL) {
      return fail(162);
    }
    fd = open("/proc/cpuinfo", O_RDONLY);
    if (fd < 0) {
      return fail(163);
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 8 || strstr(buf, "processor") == NULL) {
      return fail(164);
    }
    fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) {
      return fail(165);
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 8 || strstr(buf, "Pid:") == NULL) {
      return fail(166);
    }
    buf[n] = '\0';
    if (strstr(buf, "Uid:\t0\t0\t0\t0") == NULL ||
        strstr(buf, "Gid:\t0\t0\t0\t0") == NULL) {
      return fail(169);
    }
    /* readlink /proc/self/fd/1 -> console or path */
    int ln = readlink_path("/proc/self/fd/1", buf, sizeof(buf) - 1);
    if (ln <= 0) {
      return fail(167);
    }
  }
  const char proc_ok[] = "proc ok\n";
  if (write(1, proc_ok, sizeof(proc_ok) - 1) != (ssize_t)(sizeof(proc_ok) - 1)) {
    return fail(168);
  }

  /* Process credentials: boot as root; setgroups / seteuid / setuid in a child
   * so the rest of the smoke suite keeps uid 0. */
  {
    pid_t child = fork();
    if (child < 0) {
      return fail(180);
    }
    if (child == 0) {
      gid_t groups[8];
      if (getuid() != 0 || geteuid() != 0 || getgid() != 0 || getegid() != 0) {
        _exit(181);
      }
      if (getgroups(0, NULL) != 0) {
        _exit(182);
      }
      groups[0] = 10;
      groups[1] = 20;
      if (setgroups(2, groups) != 0) {
        _exit(183);
      }
      if (getgroups(0, NULL) != 2) {
        _exit(184);
      }
      if (getgroups(2, groups) != 2 || groups[0] != 10 || groups[1] != 20) {
        _exit(185);
      }
      if (setgid(1000) != 0 || getgid() != 1000 || getegid() != 1000) {
        _exit(186);
      }
      if (seteuid(1000) != 0 || geteuid() != 1000 || getuid() != 0) {
        _exit(187);
      }
      /* Non-root cannot setgroups. */
      if (setgroups(0, NULL) == 0) {
        _exit(188);
      }
      if (seteuid(0) != 0 || geteuid() != 0) {
        _exit(189);
      }
      if (setuid(1000) != 0 || getuid() != 1000 || geteuid() != 1000) {
        _exit(190);
      }
      /* Fully dropped; cannot regain root. */
      if (setuid(0) == 0 || seteuid(0) == 0) {
        _exit(191);
      }
      _exit(0);
    }
    int wst = 0;
    if (waitpid(child, &wst, 0) != child || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
      return fail(192);
    }
  }
  const char cred_ok[] = "cred ok\n";
  if (write(1, cred_ok, sizeof(cred_ok) - 1) !=
      (ssize_t)(sizeof(cred_ok) - 1)) {
    return fail(193);
  }

  /* System pid_max / threads_max via daveos_syslimit. */
  {
    unsigned long long old = 0;
    unsigned long long neu = 512;
    if (daveos_syslimit(DAVEOS_LIMIT_PID_MAX, NULL, &old) != 0 || old == 0) {
      return fail(170);
    }
    if (daveos_syslimit(DAVEOS_LIMIT_PID_MAX, &neu, &old) != 0 || neu != 512) {
      return fail(171);
    }
    unsigned long long cur = 0;
    if (daveos_syslimit(DAVEOS_LIMIT_PID_MAX, NULL, &cur) != 0 || cur != 512) {
      return fail(172);
    }
    neu = old; /* restore */
    if (daveos_syslimit(DAVEOS_LIMIT_PID_MAX, &neu, NULL) != 0) {
      return fail(173);
    }
    old = 0;
    if (daveos_syslimit(DAVEOS_LIMIT_THREADS_MAX, NULL, &old) != 0 ||
        old == 0) {
      return fail(174);
    }
  }
  const char limits_ok[] = "limits ok\n";
  if (write(1, limits_ok, sizeof(limits_ok) - 1) !=
      (ssize_t)(sizeof(limits_ok) - 1)) {
    return fail(175);
  }

  /* Orphans: M forks G, reports G's pid, and exits while G still runs. G is
   * reparented; smoke has no init, so G has no parent (ppid 0). When G exits
   * nothing can wait for it, so it is reaped and /proc/G disappears. */
  {
    int pfd[2];
    if (pipe(pfd) != 0) {
      return fail(206);
    }
    pid_t mid = fork();
    if (mid < 0) {
      return fail(207);
    }
    if (mid == 0) {
      pid_t g = fork();
      if (g < 0) {
        _exit(1);
      }
      if (g == 0) {
        close(pfd[0]);
        close(pfd[1]);
        /* Outlive M so G is an orphan when it runs. */
        poll(NULL, 0, 300);
        _exit(0);
      }
      if (write(pfd[1], &g, sizeof(g)) != (ssize_t)sizeof(g)) {
        _exit(2);
      }
      _exit(0);
    }
    close(pfd[1]);
    pid_t g = 0;
    if (read(pfd[0], &g, sizeof(g)) != (ssize_t)sizeof(g) || g <= 0) {
      return fail(208);
    }
    close(pfd[0]);
    int wst = 0;
    if (waitpid(mid, &wst, 0) != mid || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
      return fail(209);
    }
    int ppid = -1;
    if (proc_ppid(g, &ppid) != 0 || ppid != 0) {
      return fail(210);
    }
    /* Wait for G to exit and be reaped (sweep at the next syscall). */
    for (int i = 0; proc_ppid(g, &ppid) == 0; i++) {
      if (i > 200) {
        return fail(211);
      }
      poll(NULL, 0, 20);
    }
  }
  const char orphan_ok[] = "orphan ok\n";
  if (write(1, orphan_ok, sizeof(orphan_ok) - 1) !=
      (ssize_t)(sizeof(orphan_ok) - 1)) {
    return fail(212);
  }

  /* PR_SET_CHILD_SUBREAPER: S adopts the orphan G of its descendant M. G is
   * reparented to S (not to init, not to nothing), so S can wait for it. */
  {
    int pfd[2];
    if (pipe(pfd) != 0) {
      return fail(213);
    }
    pid_t s = fork();
    if (s < 0) {
      return fail(214);
    }
    if (s == 0) {
      if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0) {
        _exit(1);
      }
      int v = 0;
      if (prctl(PR_GET_CHILD_SUBREAPER, (unsigned long)(uintptr_t)&v, 0, 0,
                0) != 0 ||
          v != 1) {
        _exit(2);
      }
      pid_t m = fork();
      if (m < 0) {
        _exit(3);
      }
      if (m == 0) {
        pid_t g = fork();
        if (g < 0) {
          _exit(4);
        }
        if (g == 0) {
          close(pfd[0]);
          close(pfd[1]);
          poll(NULL, 0, 300); /* outlive M */
          _exit(7);
        }
        close(pfd[0]);
        if (write(pfd[1], &g, sizeof(g)) != (ssize_t)sizeof(g)) {
          _exit(5);
        }
        _exit(0);
      }
      close(pfd[1]);
      pid_t g = 0;
      if (read(pfd[0], &g, sizeof(g)) != (ssize_t)sizeof(g) || g <= 0) {
        _exit(6);
      }
      close(pfd[0]);
      int mst = 0;
      if (waitpid(m, &mst, 0) != m || !WIFEXITED(mst) || WEXITSTATUS(mst) != 0) {
        _exit(8);
      }
      int ppid = -1;
      if (proc_ppid(g, &ppid) != 0 || ppid != (int)getpid()) {
        _exit(9);
      }
      int gst = 0;
      if (waitpid(g, &gst, 0) != g || !WIFEXITED(gst) || WEXITSTATUS(gst) != 7) {
        _exit(10);
      }
      _exit(0);
    }
    close(pfd[0]);
    close(pfd[1]);
    int wst = 0;
    if (waitpid(s, &wst, 0) != s || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
      return fail(215);
    }
  }
  const char subreaper_ok[] = "subreaper ok\n";
  if (write(1, subreaper_ok, sizeof(subreaper_ok) - 1) !=
      (ssize_t)(sizeof(subreaper_ok) - 1)) {
    return fail(216);
  }
  return 0;
}
