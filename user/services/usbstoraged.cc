/* SCSI transparent, bulk-only transport (LUN 0). One serial request loop
 * keeps the CBW, optional data and CSW stages of each command together. */
#include "dev/mbr.h"
#include "service.h"
#include "service_usb_abi.h"

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Request;

constexpr uint32_t kSector = DAVEOS_USB_SECTOR_SIZE;
constexpr uint8_t kTestUnitReady = 0x00;
constexpr uint8_t kInquiry = 0x12;
constexpr uint8_t kReadCapacity10 = 0x25;
constexpr uint8_t kRead10 = 0x28;
constexpr uint8_t kWrite10 = 0x2a;
constexpr uint8_t kSyncCache10 = 0x35;

void put_le32(uint8_t* p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void put_be32(uint8_t* p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[3 - i] = static_cast<uint8_t>(v >> (8 * i));
}

uint32_t get_le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

uint32_t get_be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

long control(uint32_t req, void* arg) {
  return syscall(SYS_ioctl, daveos::service::kEndpointFd,
                 static_cast<long>(req), arg);
}

bool bulk(bool in, const void* buf, uint32_t size) {
  DaveosUsbBulk x{reinterpret_cast<uintptr_t>(buf), size, in ? 1u : 0u};
  return control(DAVEOS_SERVICE_IOC_USB_BULK, &x) == 0;
}

class Storage {
 public:
  bool probe() {
    uint8_t ready[6] = {kTestUnitReady};
    for (int i = 0; !command(ready, nullptr, 0, false); ++i) {
      if (failed_ || i == 4) return false;
      usleep(20000);
    }
    uint8_t inquiry[6] = {kInquiry, 0, 0, 0, 36, 0};
    uint8_t device[36]{};
    if (!command(inquiry, device, sizeof(device), true) ||
        (device[0] & 0x1f) != 0) return false;
    uint8_t capacity[10] = {kReadCapacity10};
    uint8_t data[8]{};
    if (!command(capacity, data, sizeof(data), true) ||
        get_be32(data + 4) != kSector || get_be32(data) == UINT32_MAX) {
      return false;  // no READ CAPACITY(16) / non-512-byte sectors
    }
    sectors_ = get_be32(data) + 1;
    DaveosUsbAnnounce info{};
    info.sectors = sectors_;
    if (!scan(info.partitions)) return false;
    return control(DAVEOS_SERVICE_IOC_USB_ANNOUNCE, &info) == 0;
  }

  bool serve(Endpoint& ep, const Request& req) {
    if (req.body_case() == Request::kCancelFieldNumber ||
        req.body_case() == Request::kReleaseFieldNumber) return true;
    if (req.body_case() != Request::kDriverIoFieldNumber) {
      return ep.reply(req, -ENOSYS);
    }
    const auto& io = req.driver_io();
    if (io.op() == DAVEOS_USB_SCAN) {
      DaveosPartitionTable table{};
      if (io.offset() || io.size() != sizeof(table) || req.payload_size()) {
        return ep.reply(req, -EINVAL);
      }
      if (!scan(table)) return ep.reply(req, -EIO);
      return ep.reply_data(req, sizeof(table), [&](uint8_t* dst) {
        memcpy(dst, &table, sizeof(table));
      });
    }
    if (io.op() == DAVEOS_USB_FLUSH) {
      if (io.offset() || io.size() || req.payload_size()) {
        return ep.reply(req, -EINVAL);
      }
      uint8_t sync[10] = {kSyncCache10};
      return ep.reply(req, command(sync, nullptr, 0, false) ? 0 : -EIO);
    }
    const bool read = io.op() == DAVEOS_USB_READ;
    const uint32_t size = io.size();
    const uint64_t lba = io.offset() / kSector;
    if ((!read && io.op() != DAVEOS_USB_WRITE) || io.offset() % kSector ||
        !size || size % kSector || size > sizeof(buffer_) ||
        lba + size / kSector > sectors_ ||
        req.payload_size() != (read ? 0 : size)) {
      return ep.reply(req, -EINVAL);
    }
    if (!rw10(read, static_cast<uint32_t>(lba),
              read ? buffer_ : ep.payload(), size)) {
      return ep.reply(req, -EIO);
    }
    if (!read) return ep.reply(req, 0);
    return ep.reply_data(req, size, [&](uint8_t* dst) {
      memcpy(dst, buffer_, size);
    });
  }

  bool failed() const { return failed_; }
  uint32_t sectors() const { return sectors_; }

 private:
  bool scan(DaveosPartitionTable& table) {
    if (!rw10(true, 0, buffer_, kSector)) return false;
    table = parse_mbr(buffer_, sectors_);
    return true;
  }

  template <size_t N>
  bool command(const uint8_t (&cdb)[N], const void* data, uint32_t size,
               bool in) {
    static_assert(N == 6 || N == 10);
    uint8_t cbw[31]{};
    const uint32_t tag = tag_++;
    put_le32(cbw, 0x43425355u);
    put_le32(cbw + 4, tag);
    put_le32(cbw + 8, size);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = N;
    memcpy(cbw + 15, cdb, N);
    uint8_t csw[13]{};
    if (!bulk(false, cbw, sizeof(cbw)) ||
        (size && !bulk(in, data, size)) || !bulk(true, csw, sizeof(csw)) ||
        get_le32(csw) != 0x53425355u || get_le32(csw + 4) != tag ||
        csw[12] > 1 || get_le32(csw + 8) > size) {
      // Lost framing: release the claim for reset, never replay a write.
      failed_ = true;
      return false;
    }
    return csw[12] == 0 && get_le32(csw + 8) == 0;
  }

  bool rw10(bool read, uint32_t lba, const void* buf, uint32_t size) {
    uint8_t cdb[10] = {read ? kRead10 : kWrite10};
    put_be32(cdb + 2, lba);
    cdb[7] = static_cast<uint8_t>((size / kSector) >> 8);
    cdb[8] = static_cast<uint8_t>(size / kSector);
    return command(cdb, buf, size, read);
  }

  uint32_t tag_ = 1;
  uint32_t sectors_ = 0;
  bool failed_ = false;
  uint8_t buffer_[DAVEOS_USB_BULK_MAX]{};
};

Storage disk;

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) return 1;
  // Flight can start before the first login prompt triggers xHCI. An idle
  // supervisor is ready even without media; /dev/sda requires a real probe.
  long rc = control(DAVEOS_SERVICE_IOC_USB_CLAIM, nullptr);
  if (rc == -ENXIO) {
    daveos::service::notify_ready();
    int delay_ms = 50;
    pollfd p{ep.fd(), 0, 0};
    while (rc == -ENXIO) {
      const int n = poll(&p, 1, delay_ms);
      if (n > 0) return 0;  // Endpoint revoked.
      if (n < 0 && errno != EINTR) return 1;
      rc = control(DAVEOS_SERVICE_IOC_USB_CLAIM, nullptr);
      delay_ms = delay_ms < 500 ? delay_ms * 2 : 1000;
    }
  }
  if (rc != 0 || !disk.probe()) {
    fprintf(stderr, "usbstoraged: cannot claim or probe USB storage\n");
    return 1;
  }
  fprintf(stderr, "usbstoraged: /dev/sda ready (%u sectors)\n", disk.sectors());
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    if (!disk.serve(ep, *req) || disk.failed()) break;
  }
  return disk.failed() ? 1 : 0;
}
