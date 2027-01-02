#if DAVEOS_CONFIG_SERVICES

#include "service_usb.h"

#include "blkopen.h"
#include "mutex.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <memory>
#include <new>
#include <span>

namespace {

static_assert(BLOCK_SIZE == DAVEOS_USB_SECTOR_SIZE);
constexpr uint32_t kMaxSectors = DAVEOS_USB_BULK_MAX / BLOCK_SIZE;

/* One published secondary disk. Stale open files pin only the old disk,
 * not its channels. The same endpoint can publish multiple incarnations. */
Mutex g_lock;
ServiceEndpoint* g_owner = nullptr;
BlockDevice* g_disk = nullptr;
uint64_t g_disk_id = 0;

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

class UsbDisk final : public BlockDevice {
 public:
  UsbDisk(uint32_t sectors, uint64_t id) : sectors_(sectors), id_(id) {}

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
    return transfer(sector, count, nullptr, static_cast<const uint8_t*>(in));
  }
  KStatus flush() override {
    return rpc({DAVEOS_USB_FLUSH, 0, 0}, nullptr, nullptr);
  }

  static KStatus scan(BlockDevice& device, DaveosPartitionTable& table) {
    auto& disk = static_cast<UsbDisk&>(device);
    block_begin_io(false, 1);
    auto st = disk.rpc({DAVEOS_USB_SCAN, 0, sizeof(table)},
                       reinterpret_cast<uint8_t*>(&table), nullptr);
    if (st) block_note_io(false, 1);
    return st;
  }

 private:
  KStatus rpc(const DiskIo& io, uint8_t* out, const uint8_t* in) {
    PollWaitScope unwind;
    KRefPtr<ServiceEndpoint> ep;
    {
      MutexGuard guard(g_lock);
      if (g_disk != this || !g_owner) return kerr(KError::Io);
      ep = KRefPtr<ServiceEndpoint>::share(g_owner);
    }
    // Withdrawal can race both submission and completion. The driver checks
    // the ID before touching media; we check the pinned disk again on wake.
    auto result = ep->submit_kernel(id_, kDiskIo, &io, nullptr, in,
                                    in ? io.size : 0, 0, out ? io.size : 0, out);
    if (!kis_block(result)) {
      MutexGuard guard(g_lock);
      if (g_disk != this || result) return kerr(KError::Io);
      return kerr(result.error());
    }
    const int64_t n = thread_wait_io();
    MutexGuard guard(g_lock);
    if (g_disk != this || ep->dead()) return kerr(KError::Io);
    if (n == -DAVEOS_EINTR) return kerr(KError::Intr);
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
      DiskIo io{in ? DAVEOS_USB_WRITE : DAVEOS_USB_READ,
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
  const uint64_t id_;
};

void withdraw_locked() {
  g_disk = nullptr;
  g_owner = nullptr;
  BlockNodes::unregister_disk(VFS_RDEV_SDA);
}

void shutdown_usb(ServiceEndpoint* ep) {
  MutexGuard guard(g_lock);
  if (g_owner == ep) withdraw_locked();
}

KStatus announce(ServiceEndpoint& ep, uintptr_t arg) {
  if (g_disk) return kerr(KError::Busy);
  if (ep.pipe() || ep.message_max() <
                       DAVEOS_SERVICE_PAYLOAD_OFFSET + DAVEOS_USB_BULK_MAX) {
    return kerr(KError::Inval);
  }
  DaveosUsbAnnounce info{};
  if (!UAccess::copyin(&info, arg, sizeof(info))) return kerr(KError::Fault);
  if (!info.sectors) return kerr(KError::Inval);
  if (g_disk_id == INT64_MAX) return kerr(KError::Io);
  std::unique_ptr<BlockDevice> disk(new (std::nothrow) UsbDisk(info.sectors, ++g_disk_id));
  if (!disk) return kerr(KError::Nomem);
  ep.set_driver_shutdown_hook(shutdown_usb);
  if (ep.dead()) return kerr(KError::Io);
  auto* identity = disk.get();
  auto st = BlockNodes::register_owned_disk("sda", VFS_RDEV_SDA,
                                            std::move(disk), info.partitions,
                                            UsbDisk::scan);
  if (!st) return st;
  g_disk = identity;
  g_owner = &ep;
  if (ep.dead()) {
    withdraw_locked();
    return kerr(KError::Io);
  }
  return kok();
}

}  // namespace

KResult<int64_t> service_usb_ioctl(ServiceEndpoint& ep, unsigned long req,
                                   uintptr_t arg) {
  PollWaitScope unwind;
  MutexGuard guard(g_lock);
  if (ep.dead()) return kerr_t<int64_t>(KError::Io);
  if (req == DAVEOS_SERVICE_IOC_USB_ANNOUNCE) {
    if (auto st = announce(ep, arg); !st) return kerr_t<int64_t>(st.error());
    return static_cast<int64_t>(g_disk_id);
  }
  if (req == DAVEOS_SERVICE_IOC_USB_WITHDRAW) {
    if (g_owner != &ep || arg != g_disk_id) return kerr_t<int64_t>(KError::Io);
    withdraw_locked();
    return int64_t{0};
  }
  return kerr_t<int64_t>(KError::Inval);
}

#endif  // DAVEOS_CONFIG_SERVICES
