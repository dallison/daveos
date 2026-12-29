/* DaveOS syscall() returns the raw Linux result, including negative errno. */
#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

_Static_assert(sizeof(struct landlock_path_beneath_attr) == 12, "Linux wire layout");
_Static_assert(SYS_landlock_create_ruleset == 444, "AArch64 syscall number");

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "landlock FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); \
  return 1; \
} } while (0)

#define READ LANDLOCK_ACCESS_FS_READ_FILE
#define WRITE LANDLOCK_ACCESS_FS_WRITE_FILE
#define EXEC LANDLOCK_ACCESS_FS_EXECUTE
#define SELF "/bin/demo/landlock_demo"

static long add(int fd, int parent, uint64_t access) {
  struct landlock_path_beneath_attr path = {access, parent};
  return syscall(SYS_landlock_add_rule, fd, LANDLOCK_RULE_PATH_BENEATH, &path, 0L);
}

static int denied(const char* path, int flags) {
  int fd = open(path, flags, 0600);
  if (fd < 0) return errno == EACCES;
  close(fd);
  return 0;
}

static void* inherited(void* path) {
  return denied(path, O_RDONLY) && prctl(PR_GET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) == 1
             ? NULL : (void*)1;
}

static int sandbox(const char* dir, const char* inside, const char* outside,
                   const char* link, const char* missing) {
  int before = open(outside, O_RDONLY);
  int base = open(dir, O_PATH | O_DIRECTORY);
  int lib = open("/lib", O_PATH);
  int executable = open(SELF, O_PATH);
  CHECK(before >= 0 && base >= 0 && lib >= 0 && executable >= 0);
  char c;
  CHECK(read(executable, &c, 1) < 0 && errno == EBADF);
  struct landlock_ruleset_attr attr = {
      READ | WRITE | EXEC | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_DIR |
      LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_READ_DIR};
  int fd = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0L);
  CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
  CHECK(add(fd, -1, READ) == -EBADF);
  CHECK(add(fd, base, 0) == -ENOMSG);
  CHECK(add(fd, base, LANDLOCK_ACCESS_FS_MAKE_SOCK) == -EINVAL);
  CHECK(add(fd, executable, LANDLOCK_ACCESS_FS_READ_DIR) == -EINVAL);
  CHECK(add(fd, executable, EXEC | READ) == 0);
  CHECK(add(fd, lib, READ | EXEC | LANDLOCK_ACCESS_FS_READ_DIR) == 0);
  CHECK(add(fd, base, READ | LANDLOCK_ACCESS_FS_READ_DIR) == 0);
  close(lib);
  close(executable);
  if (geteuid() == 0) CHECK(setuid(1000) == 0);
  CHECK(syscall(SYS_landlock_restrict_self, fd, 0L) == -EPERM);
  CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) == 0);
  CHECK(syscall(SYS_landlock_restrict_self, before, 0L) == -EBADFD);
  CHECK(prctl(PR_SET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) < 0 && errno == EINVAL);
  CHECK(syscall(SYS_landlock_restrict_self, fd, 1L) == -EINVAL);
  CHECK(syscall(SYS_landlock_restrict_self, fd, 0L) == 0);
  CHECK(add(fd, before, READ) == 0);  // must not widen the installed snapshot
  close(fd);
  CHECK(read(before, &c, 1) == 1 && c == 'X');
  close(before);
  int allowed = openat(base, "ok", O_RDONLY);
  CHECK(allowed >= 0);
  close(allowed);
  close(base);
  CHECK(denied(outside, O_RDONLY) && denied(link, O_RDONLY));
  CHECK(denied(inside, O_WRONLY | O_TRUNC));
  CHECK(denied(missing, O_CREAT | O_WRONLY));
  CHECK(mkdir(missing, 0700) < 0 && errno == EACCES);
  CHECK(unlink(inside) < 0 && errno == EACCES);
  CHECK(denied("/etc", O_RDONLY | O_DIRECTORY));
  pthread_t thread;
  void* result;
  CHECK(pthread_create(&thread, NULL, inherited, (void*)outside) == 0);
  CHECK(pthread_join(thread, &result) == 0 && result == NULL);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    if (!denied(outside, O_RDONLY)) _exit(2);
    execl("/bin/demo/zygote_demo", "zygote_demo", (char*)NULL);
    if (errno != EACCES) _exit(3);
    execl(SELF, SELF, "--inherited", outside, (char*)NULL);
    _exit(4);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
  attr.handled_access_fs = READ;
  fd = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0L);
  CHECK(fd >= 0 && syscall(SYS_landlock_restrict_self, fd, 0L) == 0);
  close(fd);
  CHECK(denied(inside, O_RDONLY));
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 3 && !strcmp(argv[1], "--inherited")) return inherited(argv[2]) != NULL;
  CHECK(syscall(SYS_landlock_create_ruleset, NULL, 0L, LANDLOCK_CREATE_RULESET_VERSION) == 1);
  uint64_t attr[2] = {0, 0};
  CHECK(syscall(SYS_landlock_create_ruleset, attr, 8L, 1L) == -EINVAL);
  CHECK(syscall(SYS_landlock_create_ruleset, attr, 7L, 0L) == -EINVAL);
  CHECK(syscall(SYS_landlock_create_ruleset, attr, 8L, 0L) == -ENOMSG);
  CHECK(syscall(SYS_landlock_create_ruleset, 1L, 8L, 0L) == -EFAULT);
  attr[0] = 1ULL << 13;
  CHECK(syscall(SYS_landlock_create_ruleset, attr, 8L, 0L) == -EINVAL);
  attr[0] = READ;
  attr[1] = 1;
  CHECK(syscall(SYS_landlock_create_ruleset, attr, sizeof(attr), 0L) == -E2BIG);
  attr[1] = 0;
  int fd = syscall(SYS_landlock_create_ruleset, attr, sizeof(attr), 0L);
  CHECK(fd >= 0);
  close(fd);

  char dir[64], inside[96], outside[96], link[96], missing[96];
  snprintf(dir, sizeof(dir), "/tmp/landlock-%d", getpid());
  snprintf(inside, sizeof(inside), "%s/ok", dir);
  snprintf(outside, sizeof(outside), "%s-outside", dir);
  snprintf(link, sizeof(link), "%s/link", dir);
  snprintf(missing, sizeof(missing), "%s/missing", dir);
  CHECK(mkdir(dir, 0755) == 0);
  for (int i = 0; i < 2; ++i) {
    fd = open(i ? inside : outside, O_WRONLY | O_CREAT | O_EXCL, 0644);
    CHECK(fd >= 0 && write(fd, "X", 1) == 1);
    close(fd);
  }
  CHECK(symlink(outside, link) == 0);
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) _exit(sandbox(dir, inside, outside, link, missing));
  int status;
  CHECK(waitpid(child, &status, 0) == child);
  struct stat st;
  CHECK(stat(inside, &st) == 0 && st.st_size == 1);
  CHECK(stat(missing, &st) < 0 && errno == ENOENT);
  CHECK(!unlink(link) && !unlink(inside) && !unlink(outside) && !rmdir(dir));
  CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
  puts("LANDLOCK_OK");
  return 0;
}
