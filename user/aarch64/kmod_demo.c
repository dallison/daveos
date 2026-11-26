/*
 * Smoke: load demo.ko and virtio_net.ko, then unload both.
 */
#include <davecc_daveos_syscalls.h>
#include <unistd.h>

static int fail(int code) {
  _exit(code);
  return code;
}

int main(void) {
  const char ok[] = "kmod ok\n";
  if (init_module("/lib/modules/demo.ko") != 0) {
    return fail(1);
  }
  if (delete_module("demo") != 0) {
    return fail(2);
  }
  if (init_module("/lib/modules/virtio_net.ko") != 0) {
    return fail(4);
  }
  if (delete_module("virtio_net") != 0) {
    return fail(5);
  }
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(3);
  }
  return 0;
}
