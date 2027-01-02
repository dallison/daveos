/* SCSI transparent, bulk-only transport (LUN 0). One serial request loop
 * keeps the CBW, optional data and CSW stages of each command together. */
#include "dev/mbr.h"
#include "service.h"
#include "usb_peer.h"

#include <errno.h>
#include <poll.h>
#include <stddef.h>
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

// The event loop owns both buffers. subspace_read snapshots and returns
// the request slot before we parse the header or wait for any USB stage.
constexpr size_t kHead = DAVEOS_SERVICE_PAYLOAD_OFFSET;
alignas(8) uint8_t wire[kHead + usb::kMaxData];
usb::Message msg;

void begin(usb::Op op) {
  // Peer publishes only the header and the bytes explicitly set for OUT.
  memset(static_cast<void*>(&msg), 0, offsetof(usb::Message, data));
  msg.version = usb::kVersion;
  msg.op = op;
}

class Storage {
 public:
  explicit Storage(Endpoint& ep)
      : ep_(ep), bus_(ep.fd(), DAVEOS_SERVICE_CLASS_USB_BUS) {}

  bool maintain() {
    const auto now = usb::now_ms();
    if (failed_ && disk_id_) return withdraw();
    if (now < next_check_) return true;
    if (disk_id_) {
      if (!check()) return withdraw();
      next_check_ = usb::now_ms() + 200;
      return true;
    }
    next_check_ = now + 250;
    if (!bus_.refresh()) return true;
    const auto generation = bus_.generation();
    begin(usb::Op::Claim);
    msg.kind = usb::kStorage;
    if (failed_ && generation_ == generation) msg.token = token_;
    if (bus_.call(msg) || !bus_.refresh() || bus_.generation() != generation ||
        !msg.token || msg.kind != usb::kStorage) return true;

    // A repeated Claim may return the existing interface. After loss of
    // BOT framing only a fresh incarnation (reset by usbd) is usable.
    if (failed_ && generation_ == generation && token_ == msg.token) return true;
    if (generation_ != generation || token_ != msg.token) probe_logged_ = false;
    generation_ = generation;
    token_ = msg.token;
    failed_ = false;
    if (!probe()) {
      if (!probe_logged_) fprintf(stderr, "usbstoraged: USB storage probe failed\n");
      probe_logged_ = true;
      next_check_ = usb::now_ms() + 1000;
      return true;
    }
    fprintf(stderr, "usbstoraged: /dev/sda ready (%u sectors)\n", sectors_);
    next_check_ = usb::now_ms() + 200;
    return true;
  }

  bool serve(const Request& req, size_t payload_size) {
    if (req.body_case() == Request::kCancelFieldNumber ||
        req.body_case() == Request::kReleaseFieldNumber) return ep_.ring();
    if (!disk_id_ || req.object_id() != disk_id_) return ep_.reply(req, -EIO);
    if (req.body_case() != Request::kDriverIoFieldNumber ||
        req.payload_size() != payload_size) return ep_.reply(req, -EINVAL);
    const auto& io = req.driver_io();
    if (io.op() == DAVEOS_USB_SCAN) {
      DaveosPartitionTable table{};
      if (io.offset() || io.size() != sizeof(table) || payload_size) {
        return ep_.reply(req, -EINVAL);
      }
      if (!scan(table)) return ep_.reply(req, -EIO);
      return ep_.reply_data(req, sizeof(table), [&](uint8_t* dst) {
        memcpy(dst, &table, sizeof(table));
      });
    }
    if (io.op() == DAVEOS_USB_FLUSH) {
      if (io.offset() || io.size() || payload_size) {
        return ep_.reply(req, -EINVAL);
      }
      uint8_t sync[10] = {kSyncCache10};
      return ep_.reply(req, command(sync, nullptr, 0, false) ? 0 : -EIO);
    }
    const bool read = io.op() == DAVEOS_USB_READ;
    const uint32_t size = io.size();
    const uint64_t lba = io.offset() / kSector;
    if ((!read && io.op() != DAVEOS_USB_WRITE) || io.offset() % kSector ||
        !size || size % kSector || size > usb::kMaxData ||
        lba + size / kSector > sectors_ || payload_size != (read ? 0 : size)) {
      return ep_.reply(req, -EINVAL);
    }
    if (!rw10(read, static_cast<uint32_t>(lba), size)) return ep_.reply(req, -EIO);
    if (!read) return ep_.reply(req, 0);
    return ep_.reply_data(req, size, [&](uint8_t* dst) {
      memcpy(dst, wire + kHead, size);
    });
  }

 private:
  bool withdraw() {
    if (syscall(SYS_ioctl, ep_.fd(),
                static_cast<long>(DAVEOS_SERVICE_IOC_USB_WITHDRAW), disk_id_) != 0)
      return false;
    disk_id_ = 0;
    next_check_ = usb::now_ms() + 250;
    fprintf(stderr, "usbstoraged: /dev/sda withdrawn\n");
    return true;
  }

  bool current() {
    return bus_.refresh() && bus_.generation() == generation_;
  }

  bool check() {
    if (!current()) return false;
    begin(usb::Op::Check);
    msg.token = token_;
    return bus_.call(msg) == 0 && current();
  }

  bool bulk(bool in, uint8_t* buf, uint32_t size) {
    if (!current() || !size || size > usb::kMaxData) return false;
    begin(usb::Op::Transfer);
    msg.token = token_;
    msg.in = in;
    msg.length = size;
    if (!in) {
      msg.size = size;
      memcpy(msg.data, buf, size);
    }
    // Three BOT stages share the kernel's five-second block RPC deadline.
    if (bus_.call(msg, 1500) || !current() || msg.size != (in ? size : 0)) {
      return false;
    }
    if (in) memcpy(buf, msg.data, size);
    return true;
  }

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
    if (!scan(info.partitions) || !check()) return false;
    const long id = syscall(SYS_ioctl, ep_.fd(),
                            static_cast<long>(DAVEOS_SERVICE_IOC_USB_ANNOUNCE), &info);
    if (id <= 0) return false;
    disk_id_ = id;
    return true;
  }

  bool scan(DaveosPartitionTable& table) {
    if (!rw10(true, 0, kSector)) return false;
    table = parse_mbr(wire + kHead, sectors_);
    return true;
  }

  template <size_t N>
  bool command(const uint8_t (&cdb)[N], uint8_t* data, uint32_t size,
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
      // A failed stage can have reached the device. Never replay it.
      failed_ = true;
      return false;
    }
    return csw[12] == 0 && get_le32(csw + 8) == 0;
  }

  bool rw10(bool read, uint32_t lba, uint32_t size) {
    uint8_t cdb[10] = {read ? kRead10 : kWrite10};
    put_be32(cdb + 2, lba);
    cdb[7] = static_cast<uint8_t>((size / kSector) >> 8);
    cdb[8] = static_cast<uint8_t>(size / kSector);
    return command(cdb, wire + kHead, size, read);
  }

  Endpoint& ep_;
  usb::Peer bus_;
  uint64_t generation_ = 0, token_ = 0;
  uint64_t disk_id_ = 0, next_check_ = 0;
  uint32_t tag_ = 1;
  uint32_t sectors_ = 0;
  bool failed_ = false;
  bool probe_logged_ = false;
};

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok() || ep.is_pipe() || ep.payload_max() < usb::kMaxData) return 1;
  Storage disk(ep);
  auto& requests = ep.raw_requests();
  daveos::service::notify_ready();
  while (disk.maintain()) {
    const size_t n = subspace_read(&requests, wire, sizeof(wire), false);
    if (n > sizeof(wire)) return 1;
    if (n) {
      const size_t head = n < kHead ? n : kHead;
      auto req = Request::CreateReadonly(wire, head);
      if (!disk.serve(req, n - head)) break;
      continue;
    }
    // The trigger counts wakes, not requests. Always drain the queue again
    // after consuming it, even if the wake raced the last nonblocking read.
    pollfd fds[] = {{requests.poll_fd, POLLIN, 0}, {ep.fd(), 0, 0}};
    if (poll(fds, 2, 100) < 0) {
      if (errno == EINTR) continue;
      return 1;
    }
    if (fds[1].revents || (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) break;
    if (fds[0].revents & POLLIN) {
      uint64_t count;
      if (read(fds[0].fd, &count, sizeof(count)) < 0 && errno != EINTR) return 1;
    }
  }
  return 0;
}
