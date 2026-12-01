/*
 * DaveCC's guest malloc wrapper (guest_heap.c) uses TLS thread caches and
 * HEAP_LOCK syscalls. On bare metal we are single-threaded and have no TLS
 * yet, so expose malloc/free/realloc as thin locked calls into DaveCC's
 * underlying Malloc/Free/Realloc on `__davecc_guest_heap_storage` (see
 * malloc.c). Userland DaveOS malloc grows via sbrk; the kernel keeps this
 * fixed BSS arena (DynLoad + Thread[THREADS_CAP] etc.) and does not sbrk.
 *
 * Provide __davecc_heap_thread_cleanup so cxx_tls does not pull guest_heap.o
 * (which would multiply-define malloc/free/realloc against these wrappers).
 *
 * These keep C linkage because libc expects the standard allocator symbols.
 */

#include "irqsave.h"

#include <stddef.h>
#include <stdint.h>

extern "C" {

/* Strong override of malloc.c's weak 1 MiB arena. */
alignas(16) unsigned long long
    __davecc_guest_heap_storage[((64 * 1024 * 1024) + 15) /
                                sizeof(unsigned long long)];
const unsigned long __davecc_guest_heap_storage_size =
    sizeof(__davecc_guest_heap_storage);

void* Malloc(size_t n);
void Free(void* p);
void* Realloc(void* p, size_t n);

void* malloc(size_t n) {
  IrqSave lock;
  return Malloc(n);
}

void free(void* p) {
  IrqSave lock;
  Free(p);
}

void* realloc(void* p, size_t n) {
  IrqSave lock;
  return Realloc(p, n);
}

void* calloc(size_t count, size_t size) {
  if (size != 0 && count > (size_t)-1 / size) {
    return nullptr;
  }
  size_t bytes = count * size;
  void* p = malloc(bytes);
  if (p != nullptr) {
    unsigned char* b = (unsigned char*)p;
    for (size_t i = 0; i < bytes; i++) {
      b[i] = 0;
    }
  }
  return p;
}

void __davecc_heap_thread_cleanup(void) {}

}  // extern "C"
