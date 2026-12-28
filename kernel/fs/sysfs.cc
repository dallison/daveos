#include "sysfs.h"

#include "blkopen.h"
#include "block.h"
#include "davefs.h"
#include "dev_registry.h"
#include "loaded_device.h"
#include "net.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"

#include <stdio.h>
#include <string.h>

namespace {

enum class NodeKind : uint8_t {
  Invalid = 0,
  Root = 1,
  Class = 2,
  ClassNet = 3,
  ClassTty = 4,
  Block = 5,
  NetDev = 6,
  NetAddress = 7,
  TtyDev = 8,
  TtyDevAttr = 9,
  BlockDev = 10,
  BlockSize = 11,
  Fs = 12,       /* /sys/fs */
  FsCgroup = 13, /* /sys/fs/cgroup, covered by cgroupfs */
  NetStats = 14, /* /sys/class/net/<if>/stats */
  Devices = 15,           /* /sys/devices */
  DevicesSystem = 16,     /* /sys/devices/system */
  DevicesSystemCpu = 17,  /* /sys/devices/system/cpu */
  CpuPossible = 18,
  CpuPresent = 19,
  CpuOnline = 20,
  CpuKernelMax = 21,
};

constexpr uint32_t k_kind_mask = 0xffu;
constexpr uint32_t k_idx_shift = 8;
constexpr uint32_t k_idx_mask = 0xffu;

FsNodeId make_id(NodeKind kind, uint32_t idx = 0) {
  return static_cast<FsNodeId>(static_cast<uint32_t>(kind) |
                               ((idx & k_idx_mask) << k_idx_shift));
}

NodeKind kind_of(FsNodeId id) {
  return static_cast<NodeKind>(id & k_kind_mask);
}

uint32_t idx_of(FsNodeId id) { return (id >> k_idx_shift) & k_idx_mask; }

KStatus rofs() { return kerr(KError::Inval); }

struct BlockEntry {
  const char* name;
  BlockDevice* dev;
};

size_t block_entry_count() { return BlockNodes::entry_count(); }

bool block_entry_at(size_t index, BlockEntry* out) {
  if (out == nullptr) {
    return false;
  }
  BlockNodes::Entry e{};
  if (!BlockNodes::entry_at(index, &e) || e.name == nullptr) {
    return false;
  }
  out->name = e.name;
  out->dev = e.dev;
  return true;
}

bool block_entry_by_name(std::string_view name, BlockEntry* out, uint32_t* idx) {
  size_t n = block_entry_count();
  for (size_t i = 0; i < n; i++) {
    BlockEntry e{};
    if (!block_entry_at(i, &e) || e.name == nullptr) {
      continue;
    }
    if (name == e.name) {
      if (out != nullptr) {
        *out = e;
      }
      if (idx != nullptr) {
        *idx = static_cast<uint32_t>(i);
      }
      return true;
    }
  }
  return false;
}

size_t copy_cstr(char* out, size_t out_len, const char* s) {
  if (out == nullptr || out_len == 0 || s == nullptr) {
    return 0;
  }
  size_t n = strlen(s);
  if (n >= out_len) {
    n = out_len - 1;
  }
  if (n > 0) {
    memcpy(out, s, n);
  }
  out[n] = '\0';
  return n;
}

size_t format_net_stats(NetDevice* dev, char* buf, size_t buflen) {
  if (dev == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  int n = snprintf(buf, buflen,
                   "rx_packets %llu\n"
                   "tx_packets %llu\n"
                   "rx_bytes %llu\n"
                   "tx_bytes %llu\n",
                   static_cast<unsigned long long>(dev->rx_packets()),
                   static_cast<unsigned long long>(dev->tx_packets()),
                   static_cast<unsigned long long>(dev->rx_bytes()),
                   static_cast<unsigned long long>(dev->tx_bytes()));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_net_address(NetDevice* dev, char* buf, size_t buflen) {
  if (dev == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  uint8_t mac[6]{};
  dev->mac(mac);
  int n = snprintf(buf, buflen, "%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0],
                   mac[1], mac[2], mac[3], mac[4], mac[5]);
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_tty_dev(LoadedDevice* proto, char* buf, size_t buflen) {
  if (proto == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  /* Linux-ish "major:minor"; we only have a flat rdev today. */
  int n = snprintf(buf, buflen, "%u:0\n", proto->rdev());
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_block_size(BlockDevice* dev, char* buf, size_t buflen) {
  if (dev == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  /* Linux sysfs block size attr is 512-byte sectors. */
  uint64_t sectors =
      (static_cast<uint64_t>(dev->block_count()) * dev->block_size()) / 512u;
  int n = snprintf(buf, buflen, "%llu\n",
                   static_cast<unsigned long long>(sectors));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

uint32_t cpu_count() { return g_cpu_count == 0 ? 1u : g_cpu_count; }

size_t format_cpu_list(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  uint32_t ncpu = cpu_count();
  int n = ncpu <= 1 ? snprintf(buf, buflen, "0\n")
                    : snprintf(buf, buflen, "0-%u\n", ncpu - 1u);
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_cpu_kernel_max(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  uint32_t ncpu = cpu_count();
  int n = snprintf(buf, buflen, "%u\n", ncpu == 0 ? 0u : ncpu - 1u);
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_node(FsNodeId id, char* buf, size_t buflen) {
  uint32_t idx = idx_of(id);
  switch (kind_of(id)) {
    case NodeKind::NetAddress:
      return format_net_address(NetRegistry::at(idx), buf, buflen);
    case NodeKind::NetStats:
      return format_net_stats(NetRegistry::at(idx), buf, buflen);
    case NodeKind::TtyDevAttr:
      return format_tty_dev(DevRegistry::chr_at(idx), buf, buflen);
    case NodeKind::BlockSize: {
      BlockEntry e{};
      if (!block_entry_at(idx, &e)) {
        return 0;
      }
      return format_block_size(e.dev, buf, buflen);
    }
    case NodeKind::CpuPossible:
    case NodeKind::CpuPresent:
    case NodeKind::CpuOnline:
      return format_cpu_list(buf, buflen);
    case NodeKind::CpuKernelMax:
      return format_cpu_kernel_max(buf, buflen);
    default:
      return 0;
  }
}

KStatus emit_dirent(DaveGuestDirEntry* out, uint32_t type, const char* name) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  DaveGuestDirEntry entry{};
  entry.type = type;
  size_t n = strlen(name);
  if (n >= VFS_GUEST_DIR_NAME_MAX) {
    n = VFS_GUEST_DIR_NAME_MAX - 1;
  }
  if (n > 0) {
    memcpy(entry.name, name, n);
  }
  entry.name[n] = '\0';
  *out = entry;
  return kok();
}

bool node_exists(FsNodeId id) {
  uint32_t idx = idx_of(id);
  switch (kind_of(id)) {
    case NodeKind::Root:
    case NodeKind::Class:
    case NodeKind::ClassNet:
    case NodeKind::ClassTty:
    case NodeKind::Block:
    case NodeKind::Fs:
    case NodeKind::FsCgroup:
    case NodeKind::Devices:
    case NodeKind::DevicesSystem:
    case NodeKind::DevicesSystemCpu:
    case NodeKind::CpuPossible:
    case NodeKind::CpuPresent:
    case NodeKind::CpuOnline:
    case NodeKind::CpuKernelMax:
      return true;
    case NodeKind::NetDev:
    case NodeKind::NetAddress:
    case NodeKind::NetStats:
      return NetRegistry::at(idx) != nullptr;
    case NodeKind::TtyDev:
    case NodeKind::TtyDevAttr:
      return DevRegistry::chr_at(idx) != nullptr;
    case NodeKind::BlockDev:
    case NodeKind::BlockSize: {
      BlockEntry e{};
      return block_entry_at(idx, &e);
    }
    default:
      return false;
  }
}

}  // namespace

SysFs sysfs;

FsNodeId SysFs::root_id() const { return make_id(NodeKind::Root); }

KResult<FsNodeId> SysFs::lookup_at(FsNodeId dir, std::string_view name) const {
  if (name == ".") {
    return dir;
  }
  NodeKind k = kind_of(dir);
  if (name == "..") {
    switch (k) {
      case NodeKind::Root:
        return dir;
      case NodeKind::Class:
      case NodeKind::Block:
      case NodeKind::Fs:
      case NodeKind::Devices:
        return make_id(NodeKind::Root);
      case NodeKind::FsCgroup:
        return make_id(NodeKind::Fs);
      case NodeKind::DevicesSystem:
        return make_id(NodeKind::Devices);
      case NodeKind::DevicesSystemCpu:
        return make_id(NodeKind::DevicesSystem);
      case NodeKind::CpuPossible:
      case NodeKind::CpuPresent:
      case NodeKind::CpuOnline:
      case NodeKind::CpuKernelMax:
        return make_id(NodeKind::DevicesSystemCpu);
      case NodeKind::ClassNet:
      case NodeKind::ClassTty:
        return make_id(NodeKind::Class);
      case NodeKind::NetDev:
        return make_id(NodeKind::ClassNet);
      case NodeKind::TtyDev:
        return make_id(NodeKind::ClassTty);
      case NodeKind::BlockDev:
        return make_id(NodeKind::Block);
      case NodeKind::NetAddress:
      case NodeKind::NetStats:
        return make_id(NodeKind::NetDev, idx_of(dir));
      case NodeKind::TtyDevAttr:
        return make_id(NodeKind::TtyDev, idx_of(dir));
      case NodeKind::BlockSize:
        return make_id(NodeKind::BlockDev, idx_of(dir));
      default:
        return kerr_t<FsNodeId>(KError::NotFound);
    }
  }

  if (k == NodeKind::Root) {
    if (name == "class") {
      return make_id(NodeKind::Class);
    }
    if (name == "block") {
      return make_id(NodeKind::Block);
    }
    if (name == "fs") {
      return make_id(NodeKind::Fs);
    }
    if (name == "devices") {
      return make_id(NodeKind::Devices);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::Devices) {
    if (name == "system") {
      return make_id(NodeKind::DevicesSystem);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::DevicesSystem) {
    if (name == "cpu") {
      return make_id(NodeKind::DevicesSystemCpu);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::DevicesSystemCpu) {
    if (name == "possible") {
      return make_id(NodeKind::CpuPossible);
    }
    if (name == "present") {
      return make_id(NodeKind::CpuPresent);
    }
    if (name == "online") {
      return make_id(NodeKind::CpuOnline);
    }
    if (name == "kernel_max") {
      return make_id(NodeKind::CpuKernelMax);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::Fs) {
    if (name == "cgroup") {
      return make_id(NodeKind::FsCgroup);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::Class) {
    if (name == "net") {
      return make_id(NodeKind::ClassNet);
    }
    if (name == "tty") {
      return make_id(NodeKind::ClassTty);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::ClassNet) {
    size_t n = NetRegistry::count();
    for (size_t i = 0; i < n; i++) {
      NetDevice* d = NetRegistry::at(i);
      if (d != nullptr && d->name() != nullptr && name == d->name()) {
        return make_id(NodeKind::NetDev, static_cast<uint32_t>(i));
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::ClassTty) {
    size_t n = DevRegistry::chr_count();
    for (size_t i = 0; i < n; i++) {
      LoadedDevice* d = DevRegistry::chr_at(i);
      if (d != nullptr && d->name() != nullptr && name == d->name()) {
        return make_id(NodeKind::TtyDev, static_cast<uint32_t>(i));
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::Block) {
    uint32_t idx = 0;
    if (block_entry_by_name(name, nullptr, &idx)) {
      return make_id(NodeKind::BlockDev, idx);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::NetDev) {
    if (NetRegistry::at(idx_of(dir)) == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    if (name == "address") {
      return make_id(NodeKind::NetAddress, idx_of(dir));
    }
    if (name == "stats") {
      return make_id(NodeKind::NetStats, idx_of(dir));
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::TtyDev) {
    if (name == "dev" && DevRegistry::chr_at(idx_of(dir)) != nullptr) {
      return make_id(NodeKind::TtyDevAttr, idx_of(dir));
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::BlockDev) {
    BlockEntry e{};
    if (name == "size" && block_entry_at(idx_of(dir), &e)) {
      return make_id(NodeKind::BlockSize, idx_of(dir));
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  return kerr_t<FsNodeId>(KError::NotFound);
}

KStatus SysFs::mkdir_at(FsNodeId, std::string_view) { return rofs(); }
KResult<FsNodeId> SysFs::create_file_at(FsNodeId, std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> SysFs::create_special_at(FsNodeId, std::string_view, uint32_t,
                                           uint32_t) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> SysFs::create_symlink_at(FsNodeId, std::string_view,
                                           std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KStatus SysFs::hardlink_at(FsNodeId, std::string_view, FsNodeId) {
  return rofs();
}
KStatus SysFs::unlink_at(FsNodeId, std::string_view) { return rofs(); }
KStatus SysFs::truncate(FsNodeId, uint32_t) { return rofs(); }
KStatus SysFs::set_mode(FsNodeId, uint32_t) { return rofs(); }
KStatus SysFs::set_mtime(FsNodeId, int64_t) { return rofs(); }

uint32_t SysFs::inode_mode(FsNodeId id) const {
  if (!node_exists(id)) {
    return 0;
  }
  switch (kind_of(id)) {
    case NodeKind::Root:
    case NodeKind::Class:
    case NodeKind::ClassNet:
    case NodeKind::ClassTty:
    case NodeKind::Block:
    case NodeKind::NetDev:
    case NodeKind::TtyDev:
    case NodeKind::BlockDev:
    case NodeKind::Fs:
    case NodeKind::FsCgroup:
    case NodeKind::Devices:
    case NodeKind::DevicesSystem:
    case NodeKind::DevicesSystemCpu:
      return VFS_S_IFDIR | 0555;
    case NodeKind::NetAddress:
    case NodeKind::NetStats:
    case NodeKind::TtyDevAttr:
    case NodeKind::BlockSize:
    case NodeKind::CpuPossible:
    case NodeKind::CpuPresent:
    case NodeKind::CpuOnline:
    case NodeKind::CpuKernelMax:
      return VFS_S_IFREG | 0444;
    default:
      return 0;
  }
}

KStatus SysFs::inode_status(FsNodeId id, DaveWireStatus* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  uint32_t mode = inode_mode(id);
  if (mode == 0) {
    return kerr(KError::NotFound);
  }
  memset(out, 0, sizeof(*out));
  out->device = 4; /* synthetic sysfs */
  out->inode = id;
  out->mode = mode;
  out->hard_link_count = (mode & VFS_S_IFMT) == VFS_S_IFDIR ? 2 : 1;
  int64_t now = static_cast<int64_t>(timer.realtime_ns());
  out->access_time_ns = now;
  out->modification_time_ns = now;
  out->status_change_time_ns = now;
  if ((mode & VFS_S_IFMT) == VFS_S_IFREG) {
    char tmp[128];
    out->size = format_node(id, tmp, sizeof(tmp));
  }
  return kok();
}

KResult<size_t> SysFs::child_name(FsNodeId dir, FsNodeId child, char* out,
                                  size_t out_len) const {
  if (out == nullptr || out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  NodeKind dk = kind_of(dir);
  NodeKind ck = kind_of(child);
  const char* lit = nullptr;

  if (dk == NodeKind::Root) {
    if (ck == NodeKind::Class) {
      lit = "class";
    } else if (ck == NodeKind::Block) {
      lit = "block";
    } else if (ck == NodeKind::Fs) {
      lit = "fs";
    } else if (ck == NodeKind::Devices) {
      lit = "devices";
    }
  } else if (dk == NodeKind::Fs && ck == NodeKind::FsCgroup) {
    lit = "cgroup";
  } else if (dk == NodeKind::Devices && ck == NodeKind::DevicesSystem) {
    lit = "system";
  } else if (dk == NodeKind::DevicesSystem && ck == NodeKind::DevicesSystemCpu) {
    lit = "cpu";
  } else if (dk == NodeKind::DevicesSystemCpu) {
    if (ck == NodeKind::CpuPossible) {
      lit = "possible";
    } else if (ck == NodeKind::CpuPresent) {
      lit = "present";
    } else if (ck == NodeKind::CpuOnline) {
      lit = "online";
    } else if (ck == NodeKind::CpuKernelMax) {
      lit = "kernel_max";
    }
  } else if (dk == NodeKind::Class) {
    if (ck == NodeKind::ClassNet) {
      lit = "net";
    } else if (ck == NodeKind::ClassTty) {
      lit = "tty";
    }
  } else if (dk == NodeKind::ClassNet && ck == NodeKind::NetDev) {
    NetDevice* d = NetRegistry::at(idx_of(child));
    if (d == nullptr || d->name() == nullptr) {
      return kerr_t<size_t>(KError::NotFound);
    }
    return copy_cstr(out, out_len, d->name());
  } else if (dk == NodeKind::ClassTty && ck == NodeKind::TtyDev) {
    LoadedDevice* d = DevRegistry::chr_at(idx_of(child));
    if (d == nullptr || d->name() == nullptr) {
      return kerr_t<size_t>(KError::NotFound);
    }
    return copy_cstr(out, out_len, d->name());
  } else if (dk == NodeKind::Block && ck == NodeKind::BlockDev) {
    BlockEntry e{};
    if (!block_entry_at(idx_of(child), &e) || e.name == nullptr) {
      return kerr_t<size_t>(KError::NotFound);
    }
    return copy_cstr(out, out_len, e.name);
  } else if (dk == NodeKind::NetDev && ck == NodeKind::NetAddress &&
             idx_of(dir) == idx_of(child)) {
    lit = "address";
  } else if (dk == NodeKind::NetDev && ck == NodeKind::NetStats &&
             idx_of(dir) == idx_of(child)) {
    lit = "stats";
  } else if (dk == NodeKind::TtyDev && ck == NodeKind::TtyDevAttr &&
             idx_of(dir) == idx_of(child)) {
    lit = "dev";
  } else if (dk == NodeKind::BlockDev && ck == NodeKind::BlockSize &&
             idx_of(dir) == idx_of(child)) {
    lit = "size";
  }

  if (lit == nullptr) {
    return kerr_t<size_t>(KError::NotFound);
  }
  return copy_cstr(out, out_len, lit);
}

KResult<size_t> SysFs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                   size_t len) const {
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  char tmp[192];
  size_t total = format_node(id, tmp, sizeof(tmp));
  if (offset >= total) {
    return size_t{0};
  }
  size_t avail = total - offset;
  size_t n = len < avail ? len : avail;
  memcpy(kbuf, tmp + offset, n);
  return n;
}

KResult<int64_t> SysFs::read(FsNodeId id, size_t offset, uintptr_t user_buf,
                             size_t len) const {
  char tmp[192];
  size_t total = format_node(id, tmp, sizeof(tmp));
  if (offset >= total) {
    return int64_t{0};
  }
  size_t avail = total - offset;
  size_t n = len < avail ? len : avail;
  if (n > 0 && !UAccess::copyout(user_buf, tmp + offset, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

KResult<int64_t> SysFs::write(FsNodeId, size_t, uintptr_t, size_t) {
  return kerr_t<int64_t>(KError::Inval);
}
KResult<size_t> SysFs::write_kernel(FsNodeId, size_t, const void*, size_t) {
  return kerr_t<size_t>(KError::Inval);
}

FsNodeId SysFs::cgroup_cover_id() const { return make_id(NodeKind::FsCgroup); }

KResult<int64_t> SysFs::readdir(FsNodeId dir, size_t* offset,
                                DaveGuestDirEntry* entry) const {
  if (offset == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  NodeKind k = kind_of(dir);

  if (k == NodeKind::Root) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "class"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 1) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "block"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 2) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "fs"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 3) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "devices"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::Devices) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "system"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::DevicesSystem) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "cpu"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::DevicesSystemCpu) {
    static const char* const k_ents[] = {"possible", "present", "online",
                                         "kernel_max"};
    if (*offset >= 4) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, VFS_DT_REG, k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::Fs) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "cgroup"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::Class) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "net"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 1) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "tty"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::ClassNet) {
    size_t n = NetRegistry::count();
    if (*offset >= n) {
      return int64_t{0};
    }
    NetDevice* d = NetRegistry::at(*offset);
    (*offset)++;
    if (d == nullptr || d->name() == nullptr) {
      return int64_t{0};
    }
    if (auto st = emit_dirent(entry, VFS_DT_DIR, d->name()); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::ClassTty) {
    size_t n = DevRegistry::chr_count();
    if (*offset >= n) {
      return int64_t{0};
    }
    LoadedDevice* d = DevRegistry::chr_at(*offset);
    (*offset)++;
    if (d == nullptr || d->name() == nullptr) {
      return int64_t{0};
    }
    if (auto st = emit_dirent(entry, VFS_DT_DIR, d->name()); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::Block) {
    size_t n = block_entry_count();
    if (*offset >= n) {
      return int64_t{0};
    }
    BlockEntry e{};
    if (!block_entry_at(*offset, &e) || e.name == nullptr) {
      return int64_t{0};
    }
    (*offset)++;
    if (auto st = emit_dirent(entry, VFS_DT_DIR, e.name); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::NetDev) {
    if (NetRegistry::at(idx_of(dir)) == nullptr) {
      return int64_t{0};
    }
    static const char* const k_ents[] = {"address", "stats"};
    if (*offset >= 2) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, VFS_DT_REG, k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::TtyDev) {
    if (*offset == 0 && DevRegistry::chr_at(idx_of(dir)) != nullptr) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_REG, "dev"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::BlockDev) {
    BlockEntry e{};
    if (*offset == 0 && block_entry_at(idx_of(dir), &e)) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_REG, "size"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  return kerr_t<int64_t>(KError::Inval);
}
