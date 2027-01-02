#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* --exist-ok: an already loaded module is not an error. Boot configs use it,
 * since modules outlive an AdAstra that crashes and is restarted. */
int main(int argc, char** argv) {
  const bool exist_ok = argc > 1 && strcmp(argv[1], "--exist-ok") == 0;
  const int arg = exist_ok ? 2 : 1;
  if (argc != arg + 1) {
    fprintf(stderr, "usage: insmod [--exist-ok] <path.ko>\n");
    return 1;
  }
  if (init_module(argv[arg]) != 0) {
    if (exist_ok && errno == EEXIST) {
      return 0;
    }
    fprintf(stderr, "insmod: %s: %s\n", argv[arg], strerror(errno));
    return 1;
  }
  return 0;
}
