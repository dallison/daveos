/*
 * Minimal interactive DaveOS shell.
 * Builtins: help, exit, cd, pwd, ls, mkdir, ps, echo, cat, mount, umount
 * Other tokens: fork + execvp (PATH=/bin by default).
 */
#include <davecc_daveos_syscalls.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

struct GuestDirEntry {
  uint32_t type;
  uint32_t reserved;
  char name[1024];
};

static char path_env[] = "PATH=/bin";
static char* shell_env[] = {path_env, NULL};

static void outs(const char* s) {
  if (s == NULL) {
    return;
  }
  size_t n = strlen(s);
  if (n > 0) {
    (void)write(1, s, n);
  }
}

static void out_uint(unsigned v) {
  char buf[16];
  int i = (int)sizeof(buf);
  buf[--i] = '\0';
  if (v == 0) {
    buf[--i] = '0';
  } else {
    while (v > 0 && i > 0) {
      buf[--i] = (char)('0' + (v % 10u));
      v /= 10u;
    }
  }
  outs(buf + i);
}

static int read_line(char* buf, size_t cap) {
  size_t n = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(0, &c, 1);
    if (r < 0) {
      return -1;
    }
    if (r == 0) {
      return n == 0 ? -1 : (int)n;
    }
    if (c == '\n') {
      (void)write(1, "\n", 1);
      buf[n] = '\0';
      return (int)n;
    }
    if (c == 0x04 && n == 0) {
      return -1;
    }
    if (c == 0x7f || c == 0x08) {
      if (n > 0) {
        n--;
        outs("\b \b");
      }
      continue;
    }
    if (c < 0x20) {
      continue;
    }
    if (n + 1 >= cap) {
      continue;
    }
    buf[n++] = c;
    (void)write(1, &c, 1);
  }
}

static int split_args(char* line, char** argv, int max) {
  int n = 0;
  char* p = line;
  while (*p != '\0' && n + 1 < max) {
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    if (*p == '\0') {
      break;
    }
    argv[n++] = p;
    while (*p != '\0' && *p != ' ' && *p != '\t') {
      p++;
    }
    if (*p != '\0') {
      *p++ = '\0';
    }
  }
  argv[n] = NULL;
  return n;
}

static int cmd_help(void) {
  outs("builtins: help exit cd pwd ls mkdir ps echo cat mount umount\n");
  outs("mount                      (print mount table)\n");
  outs("mount [-t type] source target\n");
  outs("  type: omit/auto/davefs | tmpfs|ramfs | bind via --bind|-B\n");
  outs("umount target\n");
  outs("other: run ELF from PATH (/bin) e.g. hello bye argtest\n");
  return 0;
}

static int cmd_cd(char** argv) {
  const char* path = argv[1] != NULL ? argv[1] : "/";
  if (chdir(path) != 0) {
    outs("cd: failed\n");
    return 1;
  }
  return 0;
}

static int cmd_pwd(void) {
  char buf[256];
  if (getcwd(buf, sizeof(buf)) == NULL) {
    outs("pwd: failed\n");
    return 1;
  }
  outs(buf);
  outs("\n");
  return 0;
}

static int cmd_ls(char** argv) {
  const char* path = argv[1] != NULL ? argv[1] : ".";
  long fd = syscall(SYS_FS_OPEN_DIRECTORY, path);
  if (fd < 0) {
    outs("ls: cannot open\n");
    return 1;
  }
  for (;;) {
    struct GuestDirEntry ent;
    memset(&ent, 0, sizeof(ent));
    long r = syscall(SYS_FS_READ_DIRECTORY, (int)fd, &ent);
    if (r <= 0) {
      break;
    }
    outs(ent.name);
    outs("\n");
  }
  (void)syscall(SYS_FS_CLOSE_DIRECTORY, (int)fd);
  return 0;
}

static int cmd_mkdir(char** argv) {
  if (argv[1] == NULL || argv[2] != NULL) {
    outs("usage: mkdir path\n");
    return 1;
  }
  if (mkdir(argv[1], 0755) != 0) {
    outs("mkdir: failed\n");
    return 1;
  }
  return 0;
}

static int cmd_ps(void) {
  struct daveos_proc_info rows[16];
  int n = daveos_getprocs(rows, 16);
  if (n < 0) {
    outs("ps: failed\n");
    return 1;
  }
  outs("  PID  PPID STATE NAME\n");
  for (int i = 0; i < n; i++) {
    outs("  ");
    out_uint(rows[i].pid);
    outs("    ");
    out_uint(rows[i].ppid);
    outs("    ");
    if (rows[i].state == 0) {
      outs("run ");
    } else if (rows[i].state == 1) {
      outs("zom ");
    } else {
      outs("stp ");
    }
    outs(rows[i].name);
    outs("\n");
  }
  return 0;
}

static int cmd_echo(char** argv) {
  for (int i = 1; argv[i] != NULL; i++) {
    if (i > 1) {
      outs(" ");
    }
    outs(argv[i]);
  }
  outs("\n");
  return 0;
}

static int cmd_cat(char** argv) {
  if (argv[1] == NULL) {
    outs("usage: cat file...\n");
    return 1;
  }
  int status = 0;
  char buf[256];
  for (int i = 1; argv[i] != NULL; i++) {
    int fd = open(argv[i], O_RDONLY);
    if (fd < 0) {
      outs("cat: ");
      outs(argv[i]);
      outs(": open failed\n");
      status = 1;
      continue;
    }
    for (;;) {
      ssize_t n = read(fd, buf, sizeof(buf));
      if (n < 0) {
        outs("cat: ");
        outs(argv[i]);
        outs(": read failed\n");
        status = 1;
        break;
      }
      if (n == 0) {
        break;
      }
      if (write(1, buf, (size_t)n) != n) {
        outs("cat: write failed\n");
        status = 1;
        break;
      }
    }
    close(fd);
  }
  return status;
}

static int cmd_mount(char** argv) {
  if (argv[1] == NULL) {
    struct daveos_mount_info rows[8];
    int n = daveos_getmounts(rows, 8);
    if (n < 0) {
      outs("mount: failed\n");
      return 1;
    }
    for (int i = 0; i < n; i++) {
      outs(rows[i].source);
      outs(" on ");
      outs(rows[i].target);
      outs(" type ");
      outs(rows[i].fstype);
      outs("\n");
    }
    return 0;
  }

  const char* type = NULL;
  unsigned long flags = 0;
  int i = 1;
  while (argv[i] != NULL && argv[i][0] == '-') {
    if (strcmp(argv[i], "-t") == 0) {
      if (argv[i + 1] == NULL) {
        outs("mount: -t needs a type\n");
        return 1;
      }
      type = argv[i + 1];
      i += 2;
    } else if (strcmp(argv[i], "--bind") == 0 || strcmp(argv[i], "-B") == 0) {
      flags |= MS_BIND;
      i += 1;
    } else {
      outs("mount: unknown option\n");
      return 1;
    }
  }
  if (argv[i] == NULL || argv[i + 1] == NULL || argv[i + 2] != NULL) {
    outs("usage: mount [-t type|--bind|-B] source target\n");
    return 1;
  }
  if (mount(argv[i], argv[i + 1], type, flags, NULL) != 0) {
    outs("mount: failed\n");
    return 1;
  }
  return 0;
}

static int cmd_umount(char** argv) {
  if (argv[1] == NULL || argv[2] != NULL) {
    outs("usage: umount target\n");
    return 1;
  }
  if (umount2(argv[1], 0) != 0) {
    outs("umount: failed\n");
    return 1;
  }
  return 0;
}

static int run_external(char** argv) {
  pid_t child = fork();
  if (child < 0) {
    outs("fork failed\n");
    return 1;
  }
  if (child == 0) {
    execvp(argv[0], argv);
    outs("exec failed: ");
    outs(argv[0]);
    outs("\n");
    _exit(127);
  }
  int st = 0;
  if (waitpid(child, &st, 0) != child) {
    outs("wait failed\n");
    return 1;
  }
  return st;
}

static int run_line(char* line) {
  char* argv[32];
  int argc = split_args(line, argv, 32);
  if (argc == 0) {
    return 0;
  }
  if (strcmp(argv[0], "help") == 0) {
    return cmd_help();
  }
  if (strcmp(argv[0], "exit") == 0) {
    return -1;
  }
  if (strcmp(argv[0], "cd") == 0) {
    return cmd_cd(argv);
  }
  if (strcmp(argv[0], "pwd") == 0) {
    return cmd_pwd();
  }
  if (strcmp(argv[0], "ls") == 0) {
    return cmd_ls(argv);
  }
  if (strcmp(argv[0], "mkdir") == 0) {
    return cmd_mkdir(argv);
  }
  if (strcmp(argv[0], "ps") == 0) {
    return cmd_ps();
  }
  if (strcmp(argv[0], "echo") == 0) {
    return cmd_echo(argv);
  }
  if (strcmp(argv[0], "cat") == 0) {
    return cmd_cat(argv);
  }
  if (strcmp(argv[0], "mount") == 0) {
    return cmd_mount(argv);
  }
  if (strcmp(argv[0], "umount") == 0) {
    return cmd_umount(argv);
  }
  return run_external(argv);
}

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  environ = shell_env;

  outs("DaveOS shell — type help\n");
  for (;;) {
    char cwd[128];
    char line[256];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
      outs(cwd);
    }
    outs("> ");
    if (read_line(line, sizeof(line)) < 0) {
      outs("\n");
      break;
    }
    int rc = run_line(line);
    if (rc < 0) {
      break;
    }
  }
  outs("bye\n");
  return 0;
}
