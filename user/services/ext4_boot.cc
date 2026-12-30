// Static first stage. The child never execs from the volume it serves.
#include "service_admin.h"

#include <stdio.h>
#include <sys/wait.h>

int serve_ext4(int endpoint, int ready);

namespace {
int driver(int ready) {
  namespace service = daveos::service;
  // Keep the binding in the child: neither fd may leak through PID 1's exec.
  int binding = service::bind(DAVEOS_SERVICE_CLASS_EXT4);
  if (binding < 0) return 1;
  int endpoint = service::make_endpoint(binding);
  if (endpoint < 0 || setgid(65534) || setuid(65534)) return 1;
  return serve_ext4(endpoint, ready);
}
}  // namespace

int main() {
  int ready[2];
  if (pipe(ready) < 0) return 1;
  pid_t child = fork();
  if (child < 0) return 1;
  if (!child) {
    close(ready[0]);
    _exit(driver(ready[1]));
  }
  close(ready[1]);
  char byte;
  bool attached = read(ready[0], &byte, 1) == 1 && byte == '1';
  close(ready[0]);
  if (attached) {
    long result = syscall(SYS_mount, "/dev/vda", "/", "svcext4", 0L, 0L);
    if (!result) {
      printf("ext4_boot: root mounted by ext4d pid %d\n", child);
      char* args[] = {const_cast<char*>("/sbin/init"), nullptr};
      char driver_pid[48];
      snprintf(driver_pid, sizeof(driver_pid), "DAVEOS_ROOT_EXT4D_PID=%d", child);
      char* env[] = {driver_pid, nullptr};
      execve(args[0], args, env);
      fprintf(stderr, "ext4_boot: exec init failed: %d\n", errno);
    } else {
      fprintf(stderr, "ext4_boot: root mount failed: %ld\n", result);
    }
  } else {
    fprintf(stderr, "ext4_boot: driver failed before attach\n");
  }
  kill(child, SIGKILL);
  while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
  return 1;
}
