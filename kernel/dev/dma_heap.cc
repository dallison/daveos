#include "dma_heap.h"

#include "dmabuf.h"
#include "file.h"
#include "pmem.h"
#include "process.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>

DmaHeapDevice::DmaHeapDevice(int flags)
    : LoadedDevice(VFS_RDEV_DMA_HEAP, "dma_heap", flags) {}

KResult<std::unique_ptr<LoadedDevice>> DmaHeapDevice::open(int flags) const {
  auto* inst = new (std::nothrow) DmaHeapDevice(flags);
  if (inst == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  return std::unique_ptr<LoadedDevice>(inst);
}

KResult<int64_t> DmaHeapDevice::ioctl(unsigned long req, uintptr_t arg) {
  if (req != DMA_HEAP_IOCTL_ALLOC) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (arg == 0) {
    return kerr_t<int64_t>(KError::Fault);
  }
  dma_heap_allocation_data data{};
  if (!UAccess::copyin(&data, arg, sizeof(data))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  const int acc = static_cast<int>(data.fd_flags & 3u);
  if ((data.fd_flags & ~DMA_HEAP_VALID_FD_FLAGS) != 0 || acc == 3 ||
      data.heap_flags != 0 || data.len == 0 || data.len > PMEM_MAX_BYTES) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Process* cur = Process::current;
  if (cur == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto owned = PmemBuf::create(static_cast<size_t>(data.len), 0);
  if (!owned) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  owned->set_dmabuf();
  auto f = File::open_pmem(std::move(owned), acc);
  if (!f) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  auto installed = cur->fds.adopt_file(f.release());
  if (!installed) {
    return kerr_t<int64_t>(installed.error());
  }
  const int fd = *installed;
  if ((data.fd_flags & DMA_HEAP_FD_CLOEXEC) != 0) {
    cur->fds.set_cloexec(fd, true);
  }
  data.fd = static_cast<uint32_t>(fd);
  if (!UAccess::copyout(arg, &data, sizeof(data))) {
    (void)cur->fds.close(fd);
    return kerr_t<int64_t>(KError::Fault);
  }
  return int64_t{0};
}
