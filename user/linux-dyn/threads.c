#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>

static __thread int tls_value = 7;

static void* worker(void* arg) {
  tls_value += (int)(long)arg;
  return (void*)(long)tls_value;
}

int main(void) {
  pthread_t thread;
  void* result = 0;

  tls_value = 7;
  if (pthread_create(&thread, 0, worker, (void*)5) != 0) {
    return 1;
  }
  if (pthread_join(thread, &result) != 0) {
    return 2;
  }
  if ((long)result != 12) {
    return 3;
  }
  if (tls_value != 7) {
    return 4;
  }
  if (printf("linux threads ok %d\n", tls_value) < 0) {
    return 5;
  }
  return 0;
}
