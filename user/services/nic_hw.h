#pragma once

/*
 * Shared helpers for Phase D2 userspace NIC drivers (virtionetd/genetd):
 * mediated MMIO, DMA_ALLOC queue buffers, IRQ eventfds, kernel-written
 * descriptor addresses, and announce. Everything goes through the
 * endpoint fd.
 */

#include "dma_sync.h"
#include "service.h"

#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace daveos::service::nic {

inline bool ioctl_cmd(int fd, uint32_t req, void* arg) {
  return fd_result(syscall(SYS_ioctl, fd, static_cast<long>(req), arg)) == 0;
}

inline bool rd32(int fd, uint32_t grant, uint32_t off, uint32_t* out) {
  DaveosServiceMmioRw rw{};
  rw.grant_id = grant;
  rw.offset = off;
  rw.width = 4;
  if (!ioctl_cmd(fd, DAVEOS_SERVICE_IOC_MMIO_RW, &rw)) {
    return false;
  }
  *out = static_cast<uint32_t>(rw.value);
  return true;
}

inline bool wr32(int fd, uint32_t grant, uint32_t off, uint32_t value) {
  DaveosServiceMmioRw rw{};
  rw.grant_id = grant;
  rw.offset = off;
  rw.width = 4;
  rw.is_write = 1;
  rw.value = value;
  return ioctl_cmd(fd, DAVEOS_SERVICE_IOC_MMIO_RW, &rw);
}

/* Write a validated DMA address (slot PA or DMA-buffer PA + src_off) into
 * a descriptor field or an MMIO register slice. */
inline bool dma_addr(int fd, uint32_t src_kind, uint32_t src_id,
                     uint32_t src_off, uint32_t dst_kind, uint32_t dst_id,
                     uint32_t dst_off, uint32_t shift = 0) {
  DaveosServiceNicDmaAddr da{};
  da.src_kind = src_kind;
  da.src_id = src_id;
  da.src_off = src_off;
  da.dst_kind = dst_kind;
  da.dst_id = dst_id;
  da.dst_off = dst_off;
  da.shift = shift;
  return ioctl_cmd(fd, DAVEOS_SERVICE_IOC_NIC_DMA_ADDR, &da);
}

inline bool dma_alloc(int fd, uint32_t size, uint32_t* handle, void** va) {
  DaveosServiceDmaAlloc da{};
  da.size = size;
  da.direction = DAVEOS_SERVICE_DMA_BIDIR;
  if (!ioctl_cmd(fd, DAVEOS_SERVICE_IOC_DMA_ALLOC, &da)) {
    return false;
  }
  *handle = da.handle;
  *va = reinterpret_cast<void*>(static_cast<uintptr_t>(da.va));
  return true;
}

inline bool dma_free(int fd, uint32_t handle, bool quiesced) {
  DaveosServiceDmaFree df{};
  df.handle = handle;
  df.quiesced = quiesced ? 1 : 0;
  return ioctl_cmd(fd, DAVEOS_SERVICE_IOC_DMA_FREE, &df);
}

inline bool irq_attach(int fd, uint32_t grant, int* event_fd) {
  DaveosServiceIrqAttach ia{};
  ia.grant_id = grant;
  if (!ioctl_cmd(fd, DAVEOS_SERVICE_IOC_IRQ_ATTACH, &ia)) {
    return false;
  }
  *event_fd = ia.event_fd;
  return true;
}

inline bool irq_ack(int fd, uint32_t grant) {
  uint32_t g = grant;
  return ioctl_cmd(fd, DAVEOS_SERVICE_IOC_IRQ_ACK, &g);
}

inline bool announce(int fd, uint32_t kind, const char* name,
                     const uint8_t mac[6]) {
  DaveosServiceNicAnnounce an{};
  an.kind = kind;
  an.mtu = 1500;
  std::strncpy(an.name, name, sizeof(an.name) - 1);
  std::memcpy(an.mac, mac, 6);
  return ioctl_cmd(fd, DAVEOS_SERVICE_IOC_NIC_ANNOUNCE, &an);
}

}  // namespace daveos::service::nic
