#include <stdio.h>
#include <unistd.h>

int main(void) {
  if (puts("linux hello pie ok") < 0) {
    return 1;
  }
  return 0;
}
