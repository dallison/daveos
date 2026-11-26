/*
 * Smoke test: executable dynamically linked against /lib/libcdaveos.so
 * (DT_NEEDED). Loaded via PT_INTERP /lib/ld-daveos.so.
 */
#include <unistd.h>

int main(void) {
  const char ok[] = "libc.so ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    _exit(1);
  }
  /* Avoid exit()/fini until atexit + DT_INIT_ARRAY are wired through ld.so. */
  _exit(0);
}
