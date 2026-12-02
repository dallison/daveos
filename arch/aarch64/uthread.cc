#include "uthread.h"

#include "board.h"
#include "cpu.h"
#include "pmm.h"
#include "process.h"
#include "uaccess.h"
#include "vmm.h"

#include <stdint.h>

namespace {

uintptr_t align_up(uintptr_t v, uintptr_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

}  // namespace

namespace UThread {

KStatus map_tramp(AddrSpace& as) {
  auto page = pmm.alloc();
  if (!page) {
    return kerr(KError::Nomem);
  }
  auto* code = static_cast<uint32_t*>(*page);
  /*
   * Worker entry (registers set by THREAD_CREATE):
   *   x19 = user_fn, x20 = arg, x21 = tls_init (or 0), x22 = tls_fini (or 0)
   *   tls_init → user_fn(arg) → tls_fini → THREAD_EXIT(result)
   */
  code[0] = 0xB4000055u; /* cbz x21, +2 */
  code[1] = 0xD63F02A0u; /* blr x21 */
  code[2] = 0xAA1403E0u; /* mov x0, x20 */
  code[3] = 0xD63F0260u; /* blr x19 */
  code[4] = 0xAA0003F3u; /* mov x19, x0 */
  code[5] = 0xB4000056u; /* cbz x22, +2 */
  code[6] = 0xD63F02C0u; /* blr x22 */
  code[7] = 0xAA1303E0u; /* mov x0, x19 */
  /* movz x8, #DAVEOS_SYS_THREAD_EXIT (0x101C); svc #0 */
  code[8] = 0xD2820388u;
  code[9] = 0xD4000001u;
  cpu_icache_sync();
  if (auto st = as.map_page(USER_THREAD_TRAMP_BASE,
                            virt_to_phys(reinterpret_cast<uintptr_t>(*page)),
                            VMM_PAGE_RX_EL0);
      !st) {
    pmm.free(*page);
    return st;
  }
  return as.note_vma(USER_THREAD_TRAMP_BASE, USER_THREAD_TRAMP_BASE + PAGE_SIZE,
                     VMM_PAGE_RX_EL0, false);
}

KStatus alloc_tls(Process* p, uintptr_t* base_out, size_t* size_out,
                  uint64_t* tp_out) {
  if (p == nullptr || base_out == nullptr || size_out == nullptr ||
      tp_out == nullptr) {
    return kerr(KError::Inval);
  }
  size_t memsz = p->tls_memsz;
  size_t align = p->tls_align != 0 ? p->tls_align : 16u;
  if (align < 16u) {
    align = 16u;
  }
  if (memsz == 0) {
    /* Tiny stub so TPIDR is non-null even without PT_TLS. */
    memsz = 256u;
  }
  /* TLS block base (ELF TLS ABI): TP + align_up(16, A). The compiler's local
   * exec offsets and the loader's layout use the same base. */
  size_t tcb = align > AARCH64_TLS_TCB_SIZE ? align : AARCH64_TLS_TCB_SIZE;
  size_t block = static_cast<size_t>(align_up(
      tcb + memsz, align < PAGE_SIZE ? PAGE_SIZE : align));
  auto mapped = p->mmap(0, block, DAVEOS_PROT_READ | DAVEOS_PROT_WRITE,
                        DAVEOS_MAP_PRIVATE | DAVEOS_MAP_ANONYMOUS, -1, 0);
  if (!mapped) {
    return kerr(mapped.error());
  }
  uintptr_t base = static_cast<uintptr_t>(*mapped);
  if (p->tls_init_user != 0 && p->tls_init_len > 0) {
    /* The loader's full static TLS image (main and DSO .tdata, zero for
     * .tbss). It is laid out from TP+16, same as the loader's own block. */
    size_t avail = block - AARCH64_TLS_TCB_SIZE;
    size_t len = p->tls_init_len < avail ? p->tls_init_len : avail;
    uint8_t chunk[256];
    for (size_t done = 0; done < len;) {
      size_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
      if (auto st = UAccess::copyin_process(p, chunk,
                                            p->tls_init_user + done, n);
          !st) {
        (void)p->munmap(base, block);
        return kerr(KError::Fault);
      }
      if (auto st = UAccess::copyout_process(
              p, base + AARCH64_TLS_TCB_SIZE + done, chunk, n);
          !st) {
        (void)p->munmap(base, block);
        return kerr(KError::Fault);
      }
      done += n;
    }
  } else if (p->tls_filesz > 0 && p->tls_image != nullptr &&
      p->tls_file_off + p->tls_filesz <= p->tls_image_len) {
    Process* saved = Process::current;
    Process::current = p;
    p->as.activate();
    (void)UAccess::copyout(base + tcb,
                           p->tls_image + p->tls_file_off, p->tls_filesz);
    Process::current = saved;
    if (saved != nullptr && saved->as.l1 != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }
  *base_out = base;
  *size_out = block;
  *tp_out = base; /* TPIDR_EL0 → TCB (variant I) */
  return kok();
}

}  // namespace UThread
