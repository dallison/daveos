/*
 * Smoke test: executable dynamically linked against /lib/libcdaveos.so
 * (DT_NEEDED; no dlopen). Kernel DynLoad maps the DSO at create_elf.
 */
#include <unistd.h>

int main(void) {
  const char ok[] = "libc.so ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return 1;
  }
  return 0;
}
