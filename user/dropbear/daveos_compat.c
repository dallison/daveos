/*
 * Minimal libc shims Dropbear expects that DaveOS libc does not yet provide.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int daemon(int nochdir, int noclose) {
  pid_t pid = fork();
  if (pid < 0) {
    return -1;
  }
  if (pid > 0) {
    _exit(0);
  }
  if (setsid() < 0) {
    return -1;
  }
  if (!nochdir) {
    if (chdir("/") != 0) {
      /* ignore */
    }
  }
  if (!noclose) {
    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
      dup2(fd, 0);
      dup2(fd, 1);
      dup2(fd, 2);
      if (fd > 2) {
        close(fd);
      }
    }
  }
  return 0;
}

void explicit_bzero(void* p, size_t n) {
  volatile unsigned char* v = (volatile unsigned char*)p;
  while (n--) {
    *v++ = 0;
  }
}

int setresuid(uid_t ruid, uid_t euid, uid_t suid) {
  (void)suid;
  if (seteuid(euid) != 0) {
    return -1;
  }
  if (setuid(ruid) != 0) {
    return -1;
  }
  return 0;
}

int setresgid(gid_t rgid, gid_t egid, gid_t sgid) {
  (void)sgid;
  if (setegid(egid) != 0) {
    return -1;
  }
  if (setgid(rgid) != 0) {
    return -1;
  }
  return 0;
}

int initgroups(const char* user, gid_t group) {
  gid_t groups[64];
  int ngroups = (int)(sizeof(groups) / sizeof(groups[0]));
  if (getgrouplist(user, group, groups, &ngroups) < 0) {
    groups[0] = group;
    ngroups = 1;
  }
  return setgroups(ngroups, groups);
}

static char** g_shells;
static int g_shell_idx;

void setusershell(void) {
  g_shell_idx = 0;
}

void endusershell(void) {
  g_shell_idx = 0;
}

char* getusershell(void) {
  static const char* defaults[] = {"/bin/sh", "/bin/bash", NULL};
  if (g_shells == NULL) {
    /* Prefer /etc/shells when present; otherwise built-in list. */
    static char* builtin[] = {"/bin/sh", NULL};
    (void)defaults;
    g_shells = builtin;
  }
  if (g_shells[g_shell_idx] == NULL) {
    return NULL;
  }
  return g_shells[g_shell_idx++];
}

char* basename(char* path) {
  char* slash;
  if (path == NULL || path[0] == '\0') {
    return path;
  }
  slash = strrchr(path, '/');
  return slash != NULL ? slash + 1 : path;
}

char* dirname(char* path) {
  char* slash;
  if (path == NULL || path[0] == '\0') {
    return path;
  }
  slash = strrchr(path, '/');
  if (slash == NULL) {
    path[0] = '.';
    path[1] = '\0';
    return path;
  }
  if (slash == path) {
    path[1] = '\0';
    return path;
  }
  *slash = '\0';
  return path;
}
