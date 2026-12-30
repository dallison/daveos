#pragma once

/*
 * Kernel services exported to ET_DYN .ko modules (resolved by Kmod).
 * Prefer C++ NetDevice registration over the old C ops tables.
 */
#include "block.h"
#include "loaded_device.h"
#include "net.h"
#include "usb_api.h"

#include <cstddef>
#include <cstdint>

extern "C" {

void daveos_kmod_log(const char* msg);

/* Full memory barrier, inner shareable (cpu_memory_barrier). */
void daveos_memory_barrier(void);

void* daveos_pmm_alloc(void);
void* daveos_pmm_alloc_below(uintptr_t limit_pa);
void daveos_pmm_free(void* page);
/* |n_pages| physically contiguous zeroed frames; kernel VA of the first.
 * Free each frame with daveos_pmm_free. Null on failure. */
void* daveos_pmm_alloc_contiguous(size_t n_pages);
uintptr_t daveos_virt_to_phys(uintptr_t va);
uintptr_t daveos_phys_to_virt(uintptr_t pa);

uintptr_t daveos_virtio_mmio_base(void);
uint32_t daveos_virtio_mmio_size(void);
uint32_t daveos_virtio_mmio_count(void);
uint32_t daveos_virtio_irq_base(void);

int daveos_irq_register(uint32_t irq, void (*handler)(void*), void* arg);
void daveos_unregister_irq(uint32_t irq);
void daveos_irq_enable(uint32_t irq);

/* GPIO pinmux ownership (dev/pinmux.h): claim the pins a bus needs so
 * userspace GPIO drivers refuse them. Claim returns 0 or -1 (Busy). */
int daveos_pinmux_claim(uint64_t mask);
void daveos_pinmux_release(uint64_t mask);
uint64_t daveos_pinmux_reserved(void);

/* Take ownership of a NetDevice allocated in the module (delete on remove). */
int daveos_net_add(NetDevice* dev);
void daveos_net_remove(const char* name);

/* Deliver a received Ethernet frame (L2) into the IPv4/ARP input path. */
void daveos_net_rx(NetDevice* dev, const uint8_t* data, size_t len);

void* daveos_malloc(size_t n);
void daveos_free(void* p);

/* Register a block driver. Takes ownership even on failure. Nonzero on error. */
int daveos_block_add(BlockDriver* drv);
void daveos_block_remove(const char* name);

/*
 * Hot-plug a whole BlockDevice into BlockNodes (e.g. USB /dev/sda).
 * |dev| must remain valid until daveos_block_unregister. |name| is the
 * sysfs/blkid short name ("sda"). Returns 0 or -1.
 */
int daveos_block_register(const char* name, uint32_t rdev, BlockDevice* dev);
void daveos_block_unregister(uint32_t rdev);
/* Re-read DOS MBR and create /dev/<name>N partition nodes. 0 or -1. */
int daveos_block_rescan(uint32_t rdev);

/*
 * Register during daveos_mod_init; remove during init rollback or
 * daveos_mod_exit. |name| must remain valid until removal. Opens are
 * enabled only after successful init and pin the module through release;
 * unload returns EBUSY while pinned. read/write return a byte count, or a negative
 * DAVEOS_E* value. size is the seekable length (null refuses SEEK_END).
 * Returns 0, or -1.
 */
struct DaveosChrOps {
  void* ctx;
  unsigned long long (*size)(void* ctx);
  /* |file| is the per-open cookie from |open|, or |ctx| when |open| is null. */
  long (*read)(void* file, void* buf, unsigned long len, unsigned long long pos);
  long (*write)(void* file, const void* buf, unsigned long len,
                unsigned long long pos);
  long (*ioctl)(void* file, unsigned long req, unsigned long long arg);
  /* Optional. Null |open| means read/write/ioctl receive |ctx|. */
  void* (*open)(void* ctx);
  void (*release)(void* file);
};

int daveos_chr_add(uint32_t rdev, const char* name, const DaveosChrOps* ops);
/* As above, but open requires a current process with effective UID zero. */
int daveos_chr_add_privileged(uint32_t rdev, const char* name,
                              const DaveosChrOps* ops);
void daveos_chr_remove(uint32_t rdev);

/* Create /dev-style character node. mode is permission bits. 0, -EEXIST, or -1. */
int daveos_mknod_chr(const char* path, uint32_t rdev, uint32_t mode);
/* Create /dev-style block node. mode is permission bits. 0, -EEXIST, or -1. */
int daveos_mknod_blk(const char* path, uint32_t rdev, uint32_t mode);

/* Copy between a module buffer and the current user address. 0 or -1. */
int daveos_copyin(void* dst, uintptr_t user_src, size_t len);
int daveos_copyout(uintptr_t user_dst, const void* src, size_t len);

/* Boot DTB physical address, or 0 if firmware did not pass one. */
uintptr_t daveos_boot_dtb_pa(void);

/* 1 when this kernel was built for the Pi 4. The shared hdmi module uses
 * this instead of guessing from the DTB, which U-Boot does not always pass. */
int daveos_machine_is_rpi4(void);

/* Legacy QEMU display only. 1: kernel-owned scanout, 0: memory only,
 * -1: reserved for ramfbd; the module must not publish a framebuffer. */
int daveos_ramfb_mode(uint32_t width, uint32_t height, uint32_t stride,
                      void** scanout);

/* Program HDMI0 MAI audio and publish /dev/pcm0. |pixel_clock_hz| is the
 * firmware display-timing clock when hdmi.ko could read it. 0 on success. */
int daveos_hdmi_pcm_start(uint32_t pixel_clock_hz);
void daveos_hdmi_pcm_stop(void);

/* Boot command line (NUL-terminated). Empty when firmware passed none. */
const char* daveos_cmdline(void);

/* Architected-timer nanoseconds. monotonic is since CNTPCT zero; boot is
 * since daveos_main. */
uint64_t daveos_monotonic_ns(void);
uint64_t daveos_boot_elapsed_ns(void);

/* One data-cache line. Clean pushes a CPU store out; invalidate drops it. */
void daveos_dcache_clean(uintptr_t va);
void daveos_dcache_invalidate(uintptr_t va);
/* Range variants: one DC per cache line, one outer barrier at the end. */
void daveos_dcache_clean_range(uintptr_t va, size_t len);
void daveos_dcache_clean_lines(uintptr_t va, size_t len);
void daveos_dcache_invalidate_range(uintptr_t va, size_t len);

}  // extern "C"
