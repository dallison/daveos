/*
 * Zygote-style smoke: dlopen in the parent, fork, then in the child
 * resolve symbols from the inherited handle and dlopen the same path
 * (must return the same cookie — no remap).
 */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int code) {
  char buf[16];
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

static void* open_plug(void) {
  void* h = dlopen("/lib/libplug.so", RTLD_NOW);
  if (h == NULL) {
    h = dlopen("/bin/libplug.so", RTLD_NOW);
  }
  return h;
}

/* A short or unwritable control buffer must not leave hidden fds installed. */
static int check_rights(void) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
    return fail(18);
  }
  int next = dup(0);
  int second = dup(0);
  if (next < 0 || second < 0 || close(next) != 0 || close(second) != 0) {
    return fail(19);
  }
  char byte = 'F';
  struct iovec iov = {&byte, 1};
  union {
    struct cmsghdr align;
    char data[CMSG_SPACE(2 * sizeof(int))];
  } control = {0};
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  for (int i = 0; i < 2; ++i) {
    msg.msg_control = control.data;
    msg.msg_controllen = sizeof(control.data);
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(2 * sizeof(int));
    int pair[2] = {0, 0};
    memcpy(CMSG_DATA(c), pair, sizeof(pair));
    if (sendmsg(sv[1], &msg, 0) != 1) {
      return fail(20);
    }
    if (i == 0) {
      msg.msg_control = (void*)1;
      if (recvmsg(sv[0], &msg, 0) != -1 || errno != EFAULT) {
        return fail(21);
      }
    } else {
      msg.msg_controllen = CMSG_LEN(sizeof(int));
      if (recvmsg(sv[0], &msg, 0) != 1 || !(msg.msg_flags & MSG_CTRUNC) ||
          msg.msg_controllen != CMSG_LEN(sizeof(int))) {
        return fail(22);
      }
      int received;
      memcpy(&received, CMSG_DATA(c), sizeof(received));
      if (received != next || close(received) != 0) {
        return fail(23);
      }
    }
  }
  int probe = dup(0);
  int another = dup(0);
  if (probe != next || another != second) {
    return fail(24);
  }
  close(probe);
  close(another);
  close(sv[0]);
  close(sv[1]);
  return 0;
}

/* Reading maps during startup must scale with VMAs, not reserved pages.
 * The QEMU smoke deadline catches a per-page walk of this sparse region. */
static int check_sparse_maps(void) {
  const size_t span = (size_t)1 << 40;
  void* p = mmap(NULL, span, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) return fail(25);
  int fd = open("/proc/self/maps", O_RDONLY);
  char expected[64];
  snprintf(expected, sizeof(expected), "%016llx-%016llx ---p",
           (unsigned long long)(uintptr_t)p, (unsigned long long)((uintptr_t)p + span));
  char buf[1024];
  size_t keep = 0;
  int found = 0;
  while (fd >= 0) {
    ssize_t n = read(fd, buf + keep, sizeof(buf) - keep - 1);
    if (n <= 0) break;
    size_t used = keep + (size_t)n;
    buf[used] = 0;
    if (strstr(buf, expected)) found = 1;
    keep = used < sizeof(expected) ? used : sizeof(expected);
    memmove(buf, buf + used - keep, keep);
  }
  if (fd >= 0) close(fd);
  if (munmap(p, span) != 0 || !found) return fail(26);
  return 0;
}

/* Starting a second child must not cancel the parent's first IPC watch.
 * The child closes inherited sockets before exec while sharing the epoll
 * open-file description. Only the final close removes the watch. */
static int check_epoll_fork(void) {
  int sv[2];
  int ep = epoll_create1(EPOLL_CLOEXEC);
  struct epoll_event ev = {.events = EPOLLIN};
  ev.data.u64 = 0x12345678;
  if (ep < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) ||
      epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev)) return fail(27);
  pid_t child = fork();
  if (child < 0) return fail(28);
  if (!child) {
    if (close(sv[0]) || write(sv[1], "A", 1) != 1) _exit(1);
    _exit(0);
  }
  int status;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
      WEXITSTATUS(status)) return fail(29);
  int copy = dup(sv[0]);
  /* StageZero's reaper and stopper watch two descriptors for one pidfd.
   * Removing the timed watch must not steal the reaper's notification. */
  struct epoll_event both[2];
  ev.data.u64 = 0xabcdef;
  if (copy < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, copy, &ev) ||
      epoll_wait(ep, both, 2, 0) != 2 ||
      !((both[0].data.u64 == 0x12345678 && both[1].data.u64 == 0xabcdef) ||
        (both[1].data.u64 == 0x12345678 && both[0].data.u64 == 0xabcdef)) ||
      epoll_ctl(ep, EPOLL_CTL_DEL, copy, NULL)) return fail(42);
  if (close(sv[0]) || epoll_wait(ep, &ev, 1, 0) != 1 ||
      ev.data.u64 != 0x12345678 || !(ev.events & EPOLLIN)) return fail(30);
  if (close(copy) || epoll_wait(ep, &ev, 1, 0) != 0) return fail(31);
  close(sv[1]);
  close(ep);
  return 0;
}

/* A worker blocked in a poll syscall must drop its socket reference on
 * exit_group. Otherwise the surviving IPC peer never sees EOF. */
struct wait_args {
  int socket;
  int ep;
};

static void* wait_for_input(void* arg) {
  struct wait_args* a = arg;
  if (write(a->socket, "R", 1) != 1) _exit(2);
  if (a->ep >= 0) {
    struct epoll_event ev;
    epoll_wait(a->ep, &ev, 1, -1);
  } else {
    struct pollfd fd = {.fd = a->socket, .events = POLLIN};
    poll(&fd, 1, -1);
  }
  _exit(3);
}

static int check_poll_exit(int use_epoll) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return fail(32);
  pid_t child = fork();
  if (child < 0) return fail(33);
  if (!child) {
    close(sv[0]);
    struct wait_args args = {sv[1], -1};
    if (use_epoll) {
      struct epoll_event ev = {.events = EPOLLIN};
      args.ep = epoll_create1(0);
      if (args.ep < 0 || epoll_ctl(args.ep, EPOLL_CTL_ADD, sv[1], &ev)) _exit(1);
    }
    pthread_t worker;
    if (pthread_create(&worker, NULL, wait_for_input, &args)) _exit(1);
    usleep(50000);
    _exit(0);
  }
  close(sv[1]);
  int status;
  char marker;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
      WEXITSTATUS(status) || recv(sv[0], &marker, 1, MSG_DONTWAIT) != 1 ||
      marker != 'R') return fail(34);
  if (recv(sv[0], &marker, 1, MSG_DONTWAIT) != 0) return fail(35 + use_epoll);
  struct pollfd peer = {.fd = sv[0], .events = POLLIN};
  if (poll(&peer, 1, 0) != 1 || !(peer.revents & POLLHUP) ||
      (peer.revents & POLLERR)) return fail(41);
  close(sv[0]);
  return 0;
}

/* Crashpad closes inherited descriptors while walking /proc/self/fd.
 * Removing an entry must not skip the next endpoint of a socketpair. */
static int check_fd_walk(void) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return fail(37);
  DIR* dir = opendir("/proc/self/fd");
  if (!dir) return fail(38);
  char name[2][16];
  for (int i = 0; i < 2; ++i) snprintf(name[i], sizeof(name[i]), "%d", sv[i]);
  int seen = 0;
  struct dirent* entry;
  while ((entry = readdir(dir)) != NULL) {
    for (int i = 0; i < 2; ++i) {
      if (!strcmp(entry->d_name, name[i])) {
        if (close(sv[i])) return fail(39);
        seen |= 1 << i;
      }
    }
  }
  closedir(dir);
  return seen == 3 ? 0 : fail(40);
}

int main(void) {
  int walk = check_fd_walk();
  if (walk) return walk;
  for (int ep = 0; ep <= 1; ++ep) {
    int result = check_poll_exit(ep);
    if (result) return result;
  }
  int watches = check_epoll_fork();
  if (watches != 0) return watches;
  int maps = check_sparse_maps();
  if (maps != 0) return maps;
  int rights = check_rights();
  if (rights != 0) {
    return rights;
  }
  void* h = open_plug();
  if (h == NULL) {
    return fail(1);
  }

  /* A zygote's child has to identify itself over a socket pair that the
   * parent created. SO_PEERCRED alone cannot distinguish the two. */
  int sv[2], enabled = 1;
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
      setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) != 0) {
    return fail(14);
  }
  pid_t child = fork();
  if (child < 0) {
    return fail(2);
  }

  if (child == 0) {
    close(sv[0]);
    if (send(sv[1], "Z", 1, 0) != 1) {
      return fail(15);
    }
    close(sv[1]);
    /* The first main-image lookup happens in the child. For a streamed
     * executable its symbol metadata must refer to this address space. */
    if (dlsym(RTLD_DEFAULT, "main") != (void*)&main ||
        dlsym(RTLD_DEFAULT, "missing_zygote_export") != NULL) {
      return fail(12);
    }
    /* Inherited link map: same handle must still resolve. */
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "plug_add");
    int (*answer)(void) = (int (*)(void))dlsym(h, "plug_answer");
    if (add == NULL || answer == NULL) {
      return fail(3);
    }
    if (add(20, 22) != 42 || answer() != 42) {
      return fail(4);
    }

    /* Second open must be a cache hit (identical cookie). */
    void* h2 = open_plug();
    if (h2 == NULL || h2 != h) {
      return fail(5);
    }
    if (dlclose(h2) != 0) {
      return fail(6);
    }

    const char ok[] = "zygote ok\n";
    if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
      return fail(7);
    }
    return 0;
  }

  close(sv[1]);
  char byte = 0;
  struct iovec iov = {&byte, 1};
  union {
    struct cmsghdr align;
    char data[CMSG_SPACE(sizeof(struct ucred))];
  } control = {0};
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control.data;
  msg.msg_controllen = sizeof(control.data);
  ssize_t n = recvmsg(sv[0], &msg, 0);
  close(sv[0]);
  int status = 0;
  if (waitpid(child, &status, 0) != child) {
    return fail(8);
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return fail(9);
  }
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  if (n != 1 || byte != 'Z' || !cmsg || cmsg->cmsg_level != SOL_SOCKET ||
      cmsg->cmsg_type != SCM_CREDENTIALS ||
      cmsg->cmsg_len != CMSG_LEN(sizeof(struct ucred))) {
    return fail(16);
  }
  struct ucred sender;
  memcpy(&sender, CMSG_DATA(cmsg), sizeof(sender));
  if (sender.pid != (uint32_t)child || sender.uid != getuid() ||
      sender.gid != getgid()) {
    return fail(17);
  }
  if (dlsym(RTLD_DEFAULT, "main") != (void*)&main) {
    return fail(13);
  }
  if (dlclose(h) != 0) {
    return fail(10);
  }

  const char ok[] = "zygote parent ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(11);
  }
  return 0;
}
