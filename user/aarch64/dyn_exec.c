/*
 * Smoke test: executable with DT_NEEDED on /lib/libplug.so (no dlopen).
 * Kernel DynLoad resolves plug_add / plug_answer at create_elf / exec.
 */
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

extern int plug_add(int a, int b);
extern int plug_answer(void);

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
  if (plug_add(20, 22) != 42 || plug_answer() != 42) {
    return fail(1);
  }
  const char ok[] = "dynexec ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(2);
  }
  return 0;
}
