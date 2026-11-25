/*
 * DaveCC's guest malloc wrapper (guest_heap.c) uses TLS thread caches and
 * HEAP_LOCK syscalls. On bare metal we are single-threaded and have no TLS
 * yet, so expose malloc/free/realloc as thin locked calls into DaveCC's
 * underlying Malloc/Free/Realloc, which own a 1 MiB __davecc_guest_heap_storage.
 *
 * Provide __davecc_heap_thread_cleanup so cxx_tls does not pull guest_heap.o
 * (which would multiply-define malloc/free/realloc against these wrappers).
 *
 * These keep C linkage because libc expects the standard allocator symbols.
 */

#include <stddef.h>
#include <stdint.h>

extern "C" {

void* Malloc(size_t n);
void Free(void* p);
void* Realloc(void* p, size_t n);

void cpu_disable_irqs(void);
void cpu_enable_irqs(void);

static void heap_lock(void) {
  /* Keep the allocator off the timer IRQ path (single core). */
  cpu_disable_irqs();
}

static void heap_unlock(void) { cpu_enable_irqs(); }

void* malloc(size_t n) {
  heap_lock();
  void* p = Malloc(n);
  heap_unlock();
  return p;
}

void free(void* p) {
  heap_lock();
  Free(p);
  heap_unlock();
}

void* realloc(void* p, size_t n) {
  heap_lock();
  void* r = Realloc(p, n);
  heap_unlock();
  return r;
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
