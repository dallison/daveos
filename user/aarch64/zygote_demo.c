/*
 * Zygote-style smoke: dlopen in the parent, fork, then in the child
 * resolve symbols from the inherited handle and dlopen the same path
 * (must return the same cookie — no remap).
 */
#include <dlfcn.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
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

int main(void) {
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
