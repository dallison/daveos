/*
 * Smoke test: executable dynamically linked against /lib/libcdaveos.so
 * (DT_NEEDED). Loaded via PT_INTERP /lib/ld-daveos.so.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(void) {
  const char ok[] = "libc.so ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    _exit(1);
  }
  /* ld-daveos now runs DT_INIT / INIT_ARRAY before AT_ENTRY. */
  printf("libc_dyn exit path ok\n");
  exit(0);
}
