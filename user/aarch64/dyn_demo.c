/*
 * Smoke test: dlopen /lib/libplug.so, dlsym, call, dlclose.
 */
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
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

int main(void) {
  void* h = dlopen("/lib/libplug.so", RTLD_NOW);
  if (h == NULL) {
    h = dlopen("/bin/libplug.so", RTLD_NOW);
  }
  if (h == NULL) {
    return fail(1);
  }

  int (*add)(int, int) = (int (*)(int, int))dlsym(h, "plug_add");
  int (*answer)(void) = (int (*)(void))dlsym(h, "plug_answer");
  if (add == NULL || answer == NULL) {
    return fail(2);
  }
  if (add(20, 22) != 42 || answer() != 42) {
    return fail(3);
  }
  if (dlclose(h) != 0) {
    return fail(4);
  }

  const char ok[] = "dyn ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(5);
  }
  return 0;
}
