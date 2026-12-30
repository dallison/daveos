/*
 * C ABI wrappers + explicit export table for loadable ET_DYN modules.
 */
#include "blkopen.h"
#include "block.h"
#include "board.h"
#include "cpu.h"
#include "dev_registry.h"
#include "export.h"
#include "fs_registry.h"
#include "intc.h"
#include "irq_registry.h"
#include "ipv4.h"
#include "loaded_device.h"
#include "dev/pinmux.h"
#include "net.h"
#include "pmm.h"
#include "cmdline.h"
#include "boot_timer.h"
#include "hdmi_pcm.h"
#include "kmod_api.h"
#include "timer.h"
#include "uaccess.h"
#include "usb_api.h"
#include "vfs.h"

#include <new>
#include <span>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Itanium C++ ABI typeinfo vtables (needed by C++ .ko inheritance). */
extern "C" {
extern void* _ZTVN10__cxxabiv117__class_type_infoE[];
extern void* _ZTVN10__cxxabiv120__si_class_type_infoE[];
}

extern "C" {

KStatus daveos_register_filesystem(const char* name, FsMountFn mount) {
  return FsRegistry::register_filesystem(name, mount);
}

void daveos_unregister_filesystem(const char* name) {
  FsRegistry::unregister_filesystem(name);
}

KStatus daveos_register_irq(uint32_t irq, IrqHandlerFn handler, void* arg) {
  return IrqRegistry::register_irq(irq, handler, arg);
}

int daveos_irq_register(uint32_t irq, IrqHandlerFn handler, void* arg) {
  return IrqRegistry::register_irq(irq, handler, arg) ? 0 : -1;
}

void daveos_unregister_irq(uint32_t irq) { IrqRegistry::unregister_irq(irq); }

void daveos_irq_enable(uint32_t irq) { Intc::enable_irq(irq); }

int daveos_pinmux_claim(uint64_t mask) {
  return hw_pinmux_claim(mask) ? 0 : -1;
}

void daveos_pinmux_release(uint64_t mask) { hw_pinmux_release(mask); }

uint64_t daveos_pinmux_reserved(void) { return hw_pinmux_reserved(); }

void* daveos_pmm_alloc(void) {
  auto p = pmm.alloc();
  return p ? *p : nullptr;
}

void* daveos_pmm_alloc_below(uintptr_t limit_pa) {
  auto p = pmm.alloc_below(limit_pa);
  return p ? *p : nullptr;
}

void daveos_pmm_free(void* page) {
  if (page != nullptr) {
    pmm.free(page);
  }
}

void* daveos_pmm_alloc_contiguous(size_t n_pages) {
  if (n_pages == 0) {
    return nullptr;
  }
  auto p = pmm.alloc_contiguous(n_pages);
  return p ? *p : nullptr;
}

uintptr_t daveos_virt_to_phys(uintptr_t va) { return virt_to_phys(va); }

uintptr_t daveos_phys_to_virt(uintptr_t pa) { return phys_to_virt(pa); }

uintptr_t daveos_virtio_mmio_base(void) { return BOARD_VIRTIO_MMIO_BASE; }

uint32_t daveos_virtio_mmio_size(void) {
  return static_cast<uint32_t>(BOARD_VIRTIO_MMIO_SIZE);
}

uint32_t daveos_virtio_mmio_count(void) { return BOARD_VIRTIO_MMIO_COUNT; }

uint32_t daveos_virtio_irq_base(void) { return BOARD_IRQ_VIRTIO_BASE; }

int daveos_net_add(NetDevice* dev) {
  if (dev == nullptr) {
    return -1;
  }
  return NetRegistry::add(std::unique_ptr<NetDevice>(dev)) ? 0 : -1;
}

void daveos_net_remove(const char* name) { NetRegistry::remove(name); }

/* Takes ownership of |drv| even on failure (the registry deletes it). */
int daveos_block_add(BlockDriver* drv) {
  return DevRegistry::add_block(std::unique_ptr<BlockDriver>(drv)) == kok()
             ? 0
             : -1;
}

void daveos_block_remove(const char* name) { DevRegistry::remove_block(name); }

int daveos_block_register(const char* name, uint32_t rdev, BlockDevice* dev) {
  return BlockNodes::register_disk(name, rdev, dev) == kok() ? 0 : -1;
}

void daveos_block_unregister(uint32_t rdev) {
  BlockNodes::unregister_disk(rdev);
}

int daveos_block_rescan(uint32_t rdev) {
  return BlockNodes::rescan_mbr(rdev) == kok() ? 0 : -1;
}

/*
 * Itanium C++ delete for module-owned objects (virtual deleting destructors
 * reference these). Objects come from daveos_malloc, which is malloc.
 */
void daveos_operator_delete(void* p) { free(p); }
void daveos_operator_delete_sized(void* p, size_t) { free(p); }

void daveos_net_rx(NetDevice* dev, const uint8_t* data, size_t len) {
  if (dev == nullptr || data == nullptr || len == 0) {
    return;
  }
  Ipv4::input(dev, std::span<const uint8_t>(data, len));
}

void* daveos_malloc(size_t n) { return malloc(n); }

void daveos_free(void* p) { free(p); }

void daveos_kmod_log(const char* msg) {
  if (msg != nullptr) {
    printf("%s", msg);
  }
}

void daveos_memory_barrier(void) { cpu_memory_barrier(); }

int daveos_copyin(void* dst, uintptr_t user_src, size_t len) {
  return UAccess::copyin(dst, user_src, len) ? 0 : -1;
}

int daveos_copyout(uintptr_t user_dst, const void* src, size_t len) {
  return UAccess::copyout(user_dst, src, len) ? 0 : -1;
}

int daveos_mknod_chr(const char* path, uint32_t rdev, uint32_t mode) {
  if (path == nullptr || path[0] == '\0' || rdev == 0) {
    return -1;
  }
  auto st = vfs.mknod(path, nullptr, VFS_S_IFCHR | (mode & 07777u), rdev);
  if (st) {
    return 0;
  }
  if (st.error() == KError::Exist) {
    return -DAVEOS_EEXIST;
  }
  return -1;
}

int daveos_mknod_blk(const char* path, uint32_t rdev, uint32_t mode) {
  if (path == nullptr || path[0] == '\0' || rdev == 0) {
    return -1;
  }
  auto existing = vfs.lookup(path, nullptr, true);
  if (existing && existing->kind() == VnodeKind::Block) {
    return 0;
  }
  auto st = vfs.mknod(path, nullptr, VFS_S_IFBLK | (mode & 07777u), rdev);
  if (st) {
    return 0;
  }
  if (st.error() == KError::Exist) {
    return -DAVEOS_EEXIST;
  }
  return -1;
}

extern uintptr_t boot_dtb_pa;

uintptr_t daveos_boot_dtb_pa(void) { return boot_dtb_pa; }

int daveos_machine_is_rpi4(void) {
#if defined(DAVEOS_BOARD_RPI4)
  return 1;
#else
  return 0;
#endif
}

const char* daveos_cmdline(void) { return Cmdline::raw(); }

void daveos_dcache_clean(uintptr_t va) { cpu_dcache_clean_va(va); }

void daveos_dcache_invalidate(uintptr_t va) { cpu_dcache_invalidate_va(va); }

void daveos_dcache_clean_range(uintptr_t va, size_t len) {
  cpu_dcache_clean_range(va, len);
  cpu_dma_barrier();
}

void daveos_dcache_clean_lines(uintptr_t va, size_t len) {
  cpu_dcache_clean_lines(va, len);
}

void daveos_dcache_invalidate_range(uintptr_t va, size_t len) {
  cpu_dcache_invalidate_range(va, len);
  cpu_dma_barrier();
}

/* Placement-new body for C++ .ko JUMP_SLOT `_ZnwmPv` (do not redefine
 * `operator new` — libc++ declares it constexpr). */
void* daveos_placement_new(size_t, void* p) { return p; }

}  // extern "C"

extern "C" void daveos_set_exports(const KernelExport* begin, size_t n);
extern "C" char _ZN11BlockDevice12read_sectorsEjjPv;
extern "C" char _ZN11BlockDevice13write_sectorsEjjPKv;

namespace {

const KernelExport k_exports[] = {
    {"daveos_kmod_log", reinterpret_cast<void*>(daveos_kmod_log)},
    {"daveos_memory_barrier",
     reinterpret_cast<void*>(daveos_memory_barrier)},
    {"printf", reinterpret_cast<void*>(
                   static_cast<int (*)(const char*, ...)>(::printf))},
    {"daveos_register_filesystem",
     reinterpret_cast<void*>(daveos_register_filesystem)},
    {"daveos_unregister_filesystem",
     reinterpret_cast<void*>(daveos_unregister_filesystem)},
    {"daveos_register_irq", reinterpret_cast<void*>(daveos_register_irq)},
    {"daveos_irq_register", reinterpret_cast<void*>(daveos_irq_register)},
    {"daveos_unregister_irq", reinterpret_cast<void*>(daveos_unregister_irq)},
    {"daveos_irq_enable", reinterpret_cast<void*>(daveos_irq_enable)},
    {"daveos_pinmux_claim", reinterpret_cast<void*>(daveos_pinmux_claim)},
    {"daveos_pinmux_release", reinterpret_cast<void*>(daveos_pinmux_release)},
    {"daveos_pinmux_reserved",
     reinterpret_cast<void*>(daveos_pinmux_reserved)},
    {"daveos_pmm_alloc", reinterpret_cast<void*>(daveos_pmm_alloc)},
    {"daveos_pmm_alloc_below", reinterpret_cast<void*>(daveos_pmm_alloc_below)},
    {"daveos_pmm_free", reinterpret_cast<void*>(daveos_pmm_free)},
    {"daveos_pmm_alloc_contiguous",
     reinterpret_cast<void*>(daveos_pmm_alloc_contiguous)},
    {"daveos_virt_to_phys", reinterpret_cast<void*>(daveos_virt_to_phys)},
    {"daveos_phys_to_virt", reinterpret_cast<void*>(daveos_phys_to_virt)},
    {"daveos_virtio_mmio_base",
     reinterpret_cast<void*>(daveos_virtio_mmio_base)},
    {"daveos_virtio_mmio_size",
     reinterpret_cast<void*>(daveos_virtio_mmio_size)},
    {"daveos_virtio_mmio_count",
     reinterpret_cast<void*>(daveos_virtio_mmio_count)},
    {"daveos_virtio_irq_base",
     reinterpret_cast<void*>(daveos_virtio_irq_base)},
    {"daveos_net_add", reinterpret_cast<void*>(daveos_net_add)},
    {"daveos_net_remove", reinterpret_cast<void*>(daveos_net_remove)},
    {"daveos_net_rx", reinterpret_cast<void*>(daveos_net_rx)},
    {"daveos_malloc", reinterpret_cast<void*>(daveos_malloc)},
    {"daveos_block_add", reinterpret_cast<void*>(daveos_block_add)},
    {"daveos_block_remove", reinterpret_cast<void*>(daveos_block_remove)},
    {"daveos_block_register", reinterpret_cast<void*>(daveos_block_register)},
    {"daveos_block_unregister",
     reinterpret_cast<void*>(daveos_block_unregister)},
    {"daveos_block_rescan", reinterpret_cast<void*>(daveos_block_rescan)},
    {"daveos_chr_add", reinterpret_cast<void*>(daveos_chr_add)},
    {"daveos_chr_add_privileged",
     reinterpret_cast<void*>(daveos_chr_add_privileged)},
    {"daveos_chr_remove", reinterpret_cast<void*>(daveos_chr_remove)},
    {"daveos_mknod_chr", reinterpret_cast<void*>(daveos_mknod_chr)},
    {"daveos_mknod_blk", reinterpret_cast<void*>(daveos_mknod_blk)},
    {"daveos_copyin", reinterpret_cast<void*>(daveos_copyin)},
    {"daveos_copyout", reinterpret_cast<void*>(daveos_copyout)},
    {"daveos_boot_dtb_pa", reinterpret_cast<void*>(daveos_boot_dtb_pa)},
    {"daveos_machine_is_rpi4",
     reinterpret_cast<void*>(daveos_machine_is_rpi4)},
    {"daveos_ramfb_mode", reinterpret_cast<void*>(daveos_ramfb_mode)},
    {"daveos_hdmi_pcm_start",
     reinterpret_cast<void*>(daveos_hdmi_pcm_start)},
    {"daveos_hdmi_pcm_stop", reinterpret_cast<void*>(daveos_hdmi_pcm_stop)},
    {"daveos_cmdline", reinterpret_cast<void*>(daveos_cmdline)},
    {"daveos_monotonic_ns", reinterpret_cast<void*>(daveos_monotonic_ns)},
    {"daveos_boot_elapsed_ns",
     reinterpret_cast<void*>(daveos_boot_elapsed_ns)},
    {"daveos_dcache_clean", reinterpret_cast<void*>(daveos_dcache_clean)},
    {"daveos_dcache_invalidate",
     reinterpret_cast<void*>(daveos_dcache_invalidate)},
    {"daveos_dcache_clean_range",
     reinterpret_cast<void*>(daveos_dcache_clean_range)},
    {"daveos_dcache_clean_lines",
     reinterpret_cast<void*>(daveos_dcache_clean_lines)},
    {"daveos_dcache_invalidate_range",
     reinterpret_cast<void*>(daveos_dcache_invalidate_range)},
    {"daveos_usb_open_mass_storage",
     reinterpret_cast<void*>(daveos_usb_open_mass_storage)},
    {"daveos_usb_bulk", reinterpret_cast<void*>(daveos_usb_bulk)},
    {"daveos_usb_close", reinterpret_cast<void*>(daveos_usb_close)},
    {"_ZdlPv", reinterpret_cast<void*>(daveos_operator_delete)},
    {"_ZdlPvm", reinterpret_cast<void*>(daveos_operator_delete_sized)},
    {"daveos_free", reinterpret_cast<void*>(daveos_free)},
    {"memset", reinterpret_cast<void*>(
                   static_cast<void* (*)(void*, int, size_t)>(::memset))},
    {"memcpy", reinterpret_cast<void*>(static_cast<void* (*)(
                   void*, const void*, size_t)>(::memcpy))},
    {"_ZSt7nothrow",
     reinterpret_cast<void*>(const_cast<std::nothrow_t*>(&std::nothrow))},
    {"_ZnwmPv", reinterpret_cast<void*>(daveos_placement_new)},
    /* Loadable BlockDevice subclasses emit the base vtable, which names
     * these out-of-line methods. */
    {"_ZN11BlockDevice12read_sectorsEjjPv",
     reinterpret_cast<void*>(&_ZN11BlockDevice12read_sectorsEjjPv)},
    {"_ZN11BlockDevice13write_sectorsEjjPKv",
     reinterpret_cast<void*>(&_ZN11BlockDevice13write_sectorsEjjPKv)},
    {"_ZTVN10__cxxabiv117__class_type_infoE",
     reinterpret_cast<void*>(_ZTVN10__cxxabiv117__class_type_infoE)},
    {"_ZTVN10__cxxabiv120__si_class_type_infoE",
     reinterpret_cast<void*>(_ZTVN10__cxxabiv120__si_class_type_infoE)},
};

}  // namespace

void daveos_export_init() {
  daveos_set_exports(k_exports, sizeof(k_exports) / sizeof(k_exports[0]));
}
