/*
 * USB mass-storage block driver (bulk-only transport, SCSI transparent
 * command set). Loadable .ko. The xHCI core is built in and provides the bulk
 * endpoints through daveos_usb_*.
 *
 * Only the first matching device is used. Commands are synchronous. A
 * failed command returns -1 and does not retry.
 */
#include "kmod_api.h"
#include "vfs.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>

namespace {

constexpr uint32_t kCbwSignature = 0x43425355u; /* "USBC" */
constexpr uint32_t kCswSignature = 0x53425355u; /* "USBS" */
constexpr size_t kCbwBytes = 31;
constexpr size_t kCswBytes = 13;

constexpr uint8_t kScsiTestUnitReady = 0x00;
constexpr uint8_t kScsiInquiry = 0x12;
constexpr uint8_t kScsiReadCapacity10 = 0x25;
constexpr uint8_t kScsiRead10 = 0x28;
constexpr uint8_t kScsiWrite10 = 0x2a;

constexpr uint32_t kSectorSize = 512;
/* Largest transfer per SCSI command: 64 sectors = 32 KiB. */
constexpr uint32_t kMaxSectorsPerCommand = 64;
constexpr int kReadyRetries = 5;

int g_handle = -1;
uint32_t g_tag = 1;

void put_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

uint32_t get_le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

uint32_t get_be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

/*
 * One bulk-only command: CBW (OUT), optional data stage, CSW (IN).
 * Returns 0 only when the CSW reports success with no residue.
 */
int bot_command(const uint8_t* cdb, uint8_t cdb_len, uint8_t* data,
                uint32_t len, bool data_in) {
  uint8_t cbw[kCbwBytes] = {};
  uint32_t tag = g_tag++;
  put_le32(cbw, kCbwSignature);
  put_le32(cbw + 4, tag);
  put_le32(cbw + 8, len);
  cbw[12] = (len != 0 && data_in) ? 0x80 : 0x00;
  cbw[13] = 0; /* LUN 0 */
  cbw[14] = cdb_len;
  for (uint8_t i = 0; i < cdb_len; i++) {
    cbw[15 + i] = cdb[i];
  }
  if (daveos_usb_bulk(g_handle, 0, cbw, sizeof(cbw)) != 0) {
    return -1;
  }
  if (len != 0 &&
      daveos_usb_bulk(g_handle, data_in ? 1 : 0, data, len) != 0) {
    return -1;
  }
  uint8_t csw[kCswBytes] = {};
  if (daveos_usb_bulk(g_handle, 1, csw, sizeof(csw)) != 0) {
    return -1;
  }
  if (get_le32(csw) != kCswSignature || get_le32(csw + 4) != tag) {
    return -1;
  }
  if (csw[12] != 0) {
    return -1; /* 1 = command failed, 2 = phase error */
  }
  if (get_le32(csw + 8) != 0) {
    return -1; /* short transfer */
  }
  return 0;
}

int test_unit_ready() {
  uint8_t cdb[6] = {kScsiTestUnitReady, 0, 0, 0, 0, 0};
  return bot_command(cdb, 6, nullptr, 0, false);
}

int inquiry(uint8_t out[36]) {
  uint8_t cdb[6] = {kScsiInquiry, 0, 0, 0, 36, 0};
  return bot_command(cdb, 6, out, 36, true);
}

int read_capacity(uint32_t* last_lba, uint32_t* block_len) {
  uint8_t cdb[10] = {kScsiReadCapacity10, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  uint8_t data[8] = {};
  if (bot_command(cdb, 10, data, sizeof(data), true) != 0) {
    return -1;
  }
  *last_lba = get_be32(data);
  *block_len = get_be32(data + 4);
  return 0;
}

/* READ(10) or WRITE(10) of |count| sectors at |lba|. */
int rw10(uint8_t op, uint32_t lba, uint32_t count, uint8_t* data) {
  uint8_t cdb[10] = {};
  cdb[0] = op;
  put_be32(cdb + 2, lba);
  cdb[7] = static_cast<uint8_t>(count >> 8);
  cdb[8] = static_cast<uint8_t>(count);
  return bot_command(cdb, 10, data, count * kSectorSize, op == kScsiRead10);
}

class UsbStorage final : public BlockDevice {
 public:
  explicit UsbStorage(uint32_t nblocks) : nblocks_(nblocks) {}

  [[nodiscard]] uint32_t block_count() const override { return nblocks_; }

  [[nodiscard]] KStatus read(uint32_t block, std::span<uint8_t> out) override {
    return read_sectors(block, 1, out.data());
  }

  [[nodiscard]] KStatus write(uint32_t block,
                              std::span<const uint8_t> in) override {
    return write_sectors(block, 1, in.data());
  }

  [[nodiscard]] KStatus read_sectors(uint32_t sector, uint32_t count,
                                     void* out) override {
    return transfer(sector, count, static_cast<uint8_t*>(out), false);
  }

  [[nodiscard]] KStatus write_sectors(uint32_t sector, uint32_t count,
                                      const void* in) override {
    return transfer(sector, count, const_cast<uint8_t*>(
                                       static_cast<const uint8_t*>(in)),
                    true);
  }

 private:
  KStatus transfer(uint32_t sector, uint32_t count, uint8_t* buf, bool write) {
    if (uint64_t(sector) + count > nblocks_) {
      return kerr(KError::Inval);
    }
    while (count > 0) {
      uint32_t n = count < kMaxSectorsPerCommand ? count : kMaxSectorsPerCommand;
      int rc = rw10(write ? kScsiWrite10 : kScsiRead10, sector, n, buf);
      if (rc != 0) {
        return kerr(KError::Fault);
      }
      buf += n * kSectorSize;
      sector += n;
      count -= n;
    }
    return kok();
  }

  uint32_t nblocks_;
};

UsbStorage* g_disk = nullptr;

/* Append a NUL-terminated string to |out| without overflowing |cap|. */
void append(char* out, size_t cap, const char* s, size_t n) {
  size_t len = 0;
  while (out[len] != '\0') {
    len++;
  }
  for (size_t i = 0; i < n && len + 1 < cap; i++) {
    char c = s[i];
    if (c != '\n' && (c < 0x20 || c > 0x7e)) {
      c = ' ';
    }
    out[len++] = c;
  }
  out[len] = '\0';
}

int open_device(uint32_t* nblocks) {
  g_handle = daveos_usb_open_mass_storage();
  if (g_handle < 0) {
    daveos_kmod_log("usb-storage: no mass-storage device attached\n");
    return -1;
  }
  /* A device may report "not ready" right after configuration. */
  int ready = -1;
  for (int i = 0; i < kReadyRetries && ready != 0; i++) {
    ready = test_unit_ready();
  }
  if (ready != 0) {
    daveos_kmod_log("usb-storage: unit not ready\n");
    return -1;
  }

  uint8_t inq[36] = {};
  if (inquiry(inq) == 0) {
    char line[80] = "usb-storage: ";
    append(line, sizeof(line), reinterpret_cast<const char*>(inq + 8), 8);
    append(line, sizeof(line), " ", 1);
    append(line, sizeof(line), reinterpret_cast<const char*>(inq + 16), 16);
    append(line, sizeof(line), "\n", 1);
    daveos_kmod_log(line);
  }

  uint32_t last_lba = 0;
  uint32_t block_len = 0;
  if (read_capacity(&last_lba, &block_len) != 0) {
    daveos_kmod_log("usb-storage: read capacity failed\n");
    return -1;
  }
  if (block_len != kSectorSize) {
    daveos_kmod_log("usb-storage: unsupported block size\n");
    return -1;
  }
  *nblocks = last_lba + 1;
  return 0;
}

}  // namespace

extern "C" {

const char daveos_mod_name[] = "usb_storage";

int daveos_mod_init() {
  uint32_t nblocks = 0;
  if (open_device(&nblocks) != 0) {
    if (g_handle >= 0) {
      daveos_usb_close(g_handle);
      g_handle = -1;
    }
    return -1;
  }

  void* mem = daveos_malloc(sizeof(UsbStorage));
  if (mem == nullptr) {
    daveos_usb_close(g_handle);
    g_handle = -1;
    return -1;
  }
  g_disk = new (mem) UsbStorage(nblocks);

  /* Publish as /dev/sda for open/fdisk/dd (not a root BlockDriver). */
  if (daveos_block_register("sda", VFS_RDEV_SDA, g_disk) != 0) {
    daveos_kmod_log("usb-storage: BlockNodes register failed\n");
    g_disk->~UsbStorage();
    daveos_free(g_disk);
    g_disk = nullptr;
    daveos_usb_close(g_handle);
    g_handle = -1;
    return -1;
  }
  if (daveos_mknod_blk("/dev/sda", VFS_RDEV_SDA, 0666) != 0) {
    daveos_kmod_log("usb-storage: mknod /dev/sda failed\n");
  }
  (void)daveos_block_rescan(VFS_RDEV_SDA);

  uint8_t sector[kSectorSize] = {};
  if (g_disk->read_sectors(0, 1, sector) == kok()) {
    char line[80] = "usb-storage: /dev/sda sector 0: ";
    append(line, sizeof(line), reinterpret_cast<const char*>(sector), 16);
    append(line, sizeof(line), "\n", 1);
    daveos_kmod_log(line);
  } else {
    daveos_kmod_log("usb-storage: sector 0 read failed\n");
  }
  {
    char line[64];
    /* Avoid printf format helpers; keep the message ASCII. */
    line[0] = '\0';
    append(line, sizeof(line), "usb-storage: ready (", 20);
    /* Decimal nblocks for the log line. */
    char num[16];
    uint32_t v = nblocks;
    int n = 0;
    if (v == 0) {
      num[n++] = '0';
    } else {
      char tmp[16];
      int t = 0;
      while (v > 0 && t < 16) {
        tmp[t++] = static_cast<char>('0' + (v % 10));
        v /= 10;
      }
      while (t > 0) {
        num[n++] = tmp[--t];
      }
    }
    num[n] = '\0';
    append(line, sizeof(line), num, n);
    append(line, sizeof(line), " sectors)\n", 10);
    daveos_kmod_log(line);
  }
  return 0;
}

void daveos_mod_exit() {
  daveos_block_unregister(VFS_RDEV_SDA);
  if (g_disk != nullptr) {
    g_disk->~UsbStorage();
    daveos_free(g_disk);
    g_disk = nullptr;
  }
  daveos_usb_close(g_handle);
  g_handle = -1;
  daveos_kmod_log("usb-storage: unloaded\n");
}

}  // extern "C"
