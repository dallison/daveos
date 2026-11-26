/*
 * /bin/heaptest — grow the user heap well past the old 1 MiB BSS arena.
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main() {
  for (size_t n = 256u * 1024u; n <= 32u * 1024u * 1024u; n *= 2u) {
    char* p = static_cast<char*>(std::malloc(n));
    if (p == nullptr) {
      std::printf("malloc(%zu) FAIL\n", n);
      return 1;
    }
    p[0] = 1;
    p[n - 1] = 2;
    std::printf("malloc(%zu) ok\n", n);
    std::free(p);
  }
  std::puts("heaptest ok");
  return 0;
}
