/*
 * DaveCC's guest malloc wrapper (guest_heap.c) uses TLS thread caches and
 * HEAP_LOCK syscalls. On bare metal we are single-threaded and have no TLS
 * yet, so expose malloc/free/realloc as thin locked calls into DaveCC's
 * underlying Malloc/Free/Realloc on `__davecc_guest_heap_storage` (see
 * malloc.c). Userland DaveOS malloc grows via sbrk; the kernel keeps this
 * fixed BSS arena and does not sbrk.
 *
 * Provide __davecc_heap_thread_cleanup so cxx_tls does not pull guest_heap.o
 * (which would multiply-define malloc/free/realloc against these wrappers).
 *
 * These keep C linkage because libc expects the standard allocator symbols.
 */

#include "irqsave.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint64_t kAllocMagic = 0xA110C5AFEC0FFEE1ULL;
constexpr uint64_t kFreedMagic = 0xF4EE5AFEDEADBEEFULL;
constexpr uint64_t kTailRedzone = 0xDEADBEEFCAFEBABEULL;
constexpr unsigned char kPoisonFree = 0x6Bu;

struct alignas(16) HeapHdr {
  uint64_t magic;
  uint64_t req_size;
};

static_assert(sizeof(HeapHdr) == 16);

void check_block(const HeapHdr* hdr, const unsigned char* payload) {
  contract_assert(hdr->magic == kAllocMagic);
  uint64_t tail = 0;
  memcpy(&tail, payload + hdr->req_size, sizeof(tail));
  contract_assert(tail == kTailRedzone);
}

}  // namespace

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
  if (n > (size_t)-1 - sizeof(HeapHdr) - sizeof(uint64_t)) {
    return nullptr;
  }
  IrqSave lock;
  auto* hdr = static_cast<HeapHdr*>(Malloc(sizeof(HeapHdr) + n + sizeof(uint64_t)));
  if (hdr == nullptr) {
    return nullptr;
  }
  hdr->magic = kAllocMagic;
  hdr->req_size = n;
  auto* payload = reinterpret_cast<unsigned char*>(hdr + 1);
  uint64_t tail = kTailRedzone;
  memcpy(payload + n, &tail, sizeof(tail));
  return payload;
}

void free(void* p) {
  if (p == nullptr) {
    return;
  }
  IrqSave lock;
  auto* payload = static_cast<unsigned char*>(p);
  auto* hdr = reinterpret_cast<HeapHdr*>(payload) - 1;
  check_block(hdr, payload);
  hdr->magic = kFreedMagic;
  memset(payload, kPoisonFree, hdr->req_size + sizeof(uint64_t));
  Free(hdr);
}

void* realloc(void* p, size_t n) {
  if (p == nullptr) {
    return malloc(n);
  }
  if (n == 0) {
    free(p);
    return nullptr;
  }
  size_t old_size = 0;
  {
    IrqSave lock;
    auto* payload = static_cast<unsigned char*>(p);
    auto* hdr = reinterpret_cast<HeapHdr*>(payload) - 1;
    check_block(hdr, payload);
    old_size = hdr->req_size;
  }
  void* np = malloc(n);
  if (np == nullptr) {
    return nullptr;
  }
  size_t copy_n = old_size < n ? old_size : n;
  if (copy_n != 0) {
    memcpy(np, p, copy_n);
  }
  free(p);
  return np;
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
