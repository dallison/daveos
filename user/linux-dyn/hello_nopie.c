#include <stdio.h>
#include <unistd.h>

int main(void) {
  if (puts("linux hello nopie ok") < 0) {
    return 1;
  }
  return 0;
}
