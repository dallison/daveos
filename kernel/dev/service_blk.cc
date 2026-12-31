#if DAVEOS_CONFIG_SERVICES

#include "dev/service_blk.h"

#include "davefs.h"
#include "mutex.h"
#include "service_protocol.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"

#include <memory>
#include <new>
#include <span>

namespace {

constexpr uint32_t kMaxSectors = DAVEOS_BLK_MAX_IO / BLOCK_SIZE;

Mutex g_lock;
ServiceEndpoint* g_owner = nullptr;
BlockDevice* g_live_disk = nullptr;
std::unique_ptr<BlockDevice> g_pending_disk;

struct DiskIo {
  uint32_t op;
  uint64_t offset;
  uint32_t size;
};

constinit const ServiceIoctl kDiskIo{
    0, sizeof(DiskIo), 0,
    [](const void* in, davesvc::phaser::ServiceRequest& msg) {
      const auto& io = *static_cast<const DiskIo*>(in);
      auto* m = msg.mutable_driver_io();
      m->set_op(io.op);
      m->set_offset(io.offset);
      m->set_size(io.size);
    },
    [](const davesvc::phaser::ServiceReply& msg, void*) {
      return msg.body_case() == 0;
    }};

class VirtioServiceDisk final : public BlockDevice {
 public:
  VirtioServiceDisk(uint32_t sectors, bool read_only)
      : sectors_(sectors), read_only_(read_only) {}

  ~VirtioServiceDisk() override {
    MutexGuard guard(g_lock);
    if (g_live_disk == this) {
      g_live_disk = nullptr;
    }
  }

  uint32_t block_count() const override { return sectors_; }

  KStatus read(uint32_t sector, std::span<uint8_t> out) override {
    if (out.size() != BLOCK_SIZE) return kerr(KError::Inval);
    return read_sectors(sector, 1, out.data());
  }

  KStatus write(uint32_t sector, std::span<const uint8_t> in) override {
    if (in.size() != BLOCK_SIZE) return kerr(KError::Inval);
    return write_sectors(sector, 1, in.data());
  }

  KStatus read_sectors(uint32_t sector, uint32_t count, void* out) override {
    return transfer(sector, count, static_cast<uint8_t*>(out), nullptr);
  }

  KStatus write_sectors(uint32_t sector, uint32_t count,
                        const void* in) override {
    if (read_only_) return kerr(KError::Perm);
    return transfer(sector, count, nullptr, static_cast<const uint8_t*>(in));
  }

  KStatus flush() override {
    return rpc({DAVEOS_BLK_FLUSH, 0, 0}, nullptr, nullptr);
  }

 private:
  KStatus rpc(const DiskIo& io, uint8_t* out, const uint8_t* in) {
    PollWaitScope unwind;
    KRefPtr<ServiceEndpoint> ep;
    {
      MutexGuard guard(g_lock);
      if (g_live_disk != this || !g_owner) return kerr(KError::Io);
      ep = KRefPtr<ServiceEndpoint>::share(g_owner);
    }
    auto result = ep->submit_kernel(0, kDiskIo, &io, nullptr, in,
                                    in ? io.size : 0, 0, out ? io.size : 0, out);
    if (!kis_block(result)) return result ? kerr(KError::Io) : kerr(result.error());
    const int64_t n = thread_wait_io();
    if (n == -DAVEOS_EINTR) return kerr(KError::Intr);
    if (n == -DAVEOS_ETIMEDOUT) return kerr(KError::TimedOut);
    return n == (out ? io.size : 0) ? kok() : kerr(KError::Io);
  }

  KStatus transfer(uint32_t sector, uint32_t count, uint8_t* out,
                   const uint8_t* in) {
    if (!count) return kok();
    if ((!out && !in) || sector >= sectors_ || count > sectors_ - sector) {
      return kerr(KError::Inval);
    }
    PollWaitScope unwind;
    block_begin_io(in != nullptr, count);
    while (count) {
      const uint32_t n = count < kMaxSectors ? count : kMaxSectors;
      const uint32_t size = n * BLOCK_SIZE;
      DiskIo io{in ? DAVEOS_BLK_WRITE : DAVEOS_BLK_READ,
                uint64_t(sector) * BLOCK_SIZE, size};
      if (auto st = rpc(io, out, in); !st) return st;
      block_note_io(in != nullptr, n);
      if (out) out += size;
      if (in) in += size;
      sector += n;
      count -= n;
    }
    return kok();
  }

  const uint32_t sectors_;
  const bool read_only_;
};

void shutdown_blk(ServiceEndpoint* ep) {
  MutexGuard guard(g_lock);
  if (g_owner != ep) return;
  g_pending_disk.reset();
  g_live_disk = nullptr;
  g_owner = nullptr;
}

}  // namespace

KResult<int64_t> service_blk_ioctl(ServiceEndpoint& ep, unsigned long req,
                                   uintptr_t arg) {
  if (req != DAVEOS_SERVICE_IOC_BLK_ANNOUNCE) {
    return kerr_t<int64_t>(KError::Inval);
  }
  PollWaitScope unwind;
  MutexGuard guard(g_lock);
  if (ep.dead()) return kerr_t<int64_t>(KError::Io);
  if (g_owner != nullptr) return kerr_t<int64_t>(KError::Busy);
  if (ep.pipe() ||
      ep.message_max() < DAVEOS_SERVICE_PAYLOAD_OFFSET + DAVEOS_BLK_MAX_IO) {
    return kerr_t<int64_t>(KError::Inval);
  }
  DaveosServiceBlkAnnounce info{};
  if (!UAccess::copyin(&info, arg, sizeof(info))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (info.sectors == 0) return kerr_t<int64_t>(KError::Inval);
  std::unique_ptr<BlockDevice> disk(new (std::nothrow) VirtioServiceDisk(
      info.sectors, (info.flags & DAVEOS_BLK_FLAG_RO) != 0));
  if (!disk) return kerr_t<int64_t>(KError::Nomem);
  ep.set_driver_shutdown_hook(shutdown_blk);
  if (ep.dead()) return kerr_t<int64_t>(KError::Io);
  g_owner = &ep;
  g_live_disk = disk.get();
  g_pending_disk = std::move(disk);
  return int64_t{0};
}

std::unique_ptr<BlockDevice> service_blk_take() {
  MutexGuard guard(g_lock);
  return std::move(g_pending_disk);
}

#endif  // DAVEOS_CONFIG_SERVICES
