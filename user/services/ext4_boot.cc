// Static first stage. Neither storage child ever execs from the volume it serves.
#include "driver_identity.h"
#include "service_admin.h"

#include <stdio.h>
#include <sys/prctl.h>
#include <sys/wait.h>

int serve_virtio_blk(int endpoint, int ready);
int serve_ext4(int endpoint, int ready);

namespace {

int driver_endpoint(const char* name, uint32_t cls) {
  (void)prctl(PR_SET_NAME, name, 0L, 0L, 0L);
  namespace service = daveos::service;
  // Keep the binding in the child: neither fd may leak through PID 1's exec.
  int binding = service::bind(cls);
  if (binding < 0) return -1;
  int endpoint = service::make_endpoint(binding);
  if (endpoint < 0 || !service::drop_driver_privileges(cls)) return -1;
  return endpoint;
}

int blk_driver(int ready) {
  int endpoint = driver_endpoint("virtioblkd", DAVEOS_SERVICE_CLASS_VIRTIO_BLK);
  return endpoint < 0 ? 1 : serve_virtio_blk(endpoint, ready);
}

int fs_driver(int ready) {
  int endpoint = driver_endpoint("ext4d", DAVEOS_SERVICE_CLASS_EXT4);
  return endpoint < 0 ? 1 : serve_ext4(endpoint, ready);
}

pid_t start_child(int (*fn)(int)) {
  int ready[2];
  if (pipe(ready) < 0) return -1;
  pid_t child = fork();
  if (child < 0) {
    close(ready[0]);
    close(ready[1]);
    return -1;
  }
  if (!child) {
    close(ready[0]);
    _exit(fn(ready[1]));
  }
  close(ready[1]);
  char byte;
  bool attached = read(ready[0], &byte, 1) == 1 && byte == '1';
  close(ready[0]);
  if (!attached) {
    kill(child, SIGKILL);
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    return -1;
  }
  return child;
}

void stop_child(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGKILL);
  while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
}

}  // namespace

int main() {
  pid_t blk = start_child(blk_driver);
  if (blk < 0) {
    fprintf(stderr, "ext4_boot: virtioblkd failed before attach\n");
    return 1;
  }
  pid_t fs = start_child(fs_driver);
  if (fs < 0) {
    fprintf(stderr, "ext4_boot: ext4d failed before attach\n");
    stop_child(blk);
    return 1;
  }
  long result = syscall(SYS_mount, "/dev/vda", "/", "svcext4", 0L, 0L);
  if (!result) {
    printf("ext4_boot: root mounted by ext4d pid %d (virtioblkd pid %d)\n", fs, blk);
    char* args[] = {const_cast<char*>("/sbin/init"), nullptr};
    char fs_env[48], blk_env[48];
    snprintf(fs_env, sizeof(fs_env), "DAVEOS_ROOT_EXT4D_PID=%d", fs);
    snprintf(blk_env, sizeof(blk_env), "DAVEOS_ROOT_BLKD_PID=%d", blk);
    char* env[] = {fs_env, blk_env, nullptr};
    execve(args[0], args, env);
    fprintf(stderr, "ext4_boot: exec init failed: %d\n", errno);
  } else {
    fprintf(stderr, "ext4_boot: root mount failed: %ld\n", result);
  }
  stop_child(fs);
  stop_child(blk);
  return 1;
}
