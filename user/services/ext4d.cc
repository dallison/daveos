// Ext4 on a private kernel grant. Each mount owns its source descriptor,
// block cache and journal; the single endpoint loop serializes requests.
#include "fs/ext4.h"
#include "service.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <unordered_map>
#include <vector>

namespace {
using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;

class Image final : public BlockDevice {
 public:
  ~Image() override {
    if (fd_ >= 0) close(fd_);
  }

  int claim(Endpoint& ep, uint64_t request_id) {
    fd_ = daveos::service::fd_result(syscall(
        SYS_ioctl, ep.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_MOUNT_FD),
        &request_id));
    if (fd_ < 0) return -errno;
    struct stat st{};
    if (fstat(fd_, &st) < 0) return -errno;
    block_ = S_ISBLK(st.st_mode);
    if (!begin_request(request_id)) return -EIO;
    const off_t bytes = lseek(fd_, 0, SEEK_END);
    if (bytes < 0) return -errno;
    if (!bytes || bytes % BLOCK_SIZE || bytes / BLOCK_SIZE > UINT32_MAX)
      return -EINVAL;
    sectors_ = bytes / BLOCK_SIZE;
    return 0;
  }

  uint32_t block_count() const override { return sectors_; }
  // Validate the generation before serving even a cache hit, and select
  // the originating cgroup for this request's backing I/O.
  bool begin_request(uint64_t id) const {
    return !block_ || syscall(SYS_ioctl, fd_,
        static_cast<long>(DAVEOS_SERVICE_IOC_VOLUME_REQUEST), &id) == 0;
  }
  KStatus read(uint32_t block, std::span<uint8_t> out) override {
    if (out.size() != BLOCK_SIZE) return kerr(KError::Inval);
    return read_sectors(block, 1, out.data());
  }
  KStatus write(uint32_t block, std::span<const uint8_t> in) override {
    if (in.size() != BLOCK_SIZE) return kerr(KError::Inval);
    return write_sectors(block, 1, in.data());
  }
  KStatus read_sectors(uint32_t sector, uint32_t count, void* out) override {
    if (sector > sectors_ || count > sectors_ - sector) return kerr(KError::Inval);
    const size_t len = count * BLOCK_SIZE;
    // Device descriptors don't implement pread/pwrite. The grant is private
    // and the event loop processes exactly one request at a time.
    if (lseek(fd_, sector * BLOCK_SIZE, SEEK_SET) < 0 ||
        ::read(fd_, out, len) != static_cast<ssize_t>(len))
      return kerr(KError::Io);
    return kok();
  }
  KStatus write_sectors(uint32_t sector, uint32_t count, const void* in) override {
    if (sector > sectors_ || count > sectors_ - sector) return kerr(KError::Inval);
    const size_t len = count * BLOCK_SIZE;
    if (lseek(fd_, sector * BLOCK_SIZE, SEEK_SET) < 0 ||
        ::write(fd_, in, len) != static_cast<ssize_t>(len))
      return kerr(KError::Io);
    return kok();
  }
  KStatus flush() override { return fsync(fd_) == 0 ? kok() : kerr(KError::Io); }

 private:
  int fd_ = -1;
  bool block_ = false;
  uint32_t sectors_ = 0;
};

struct Mount {
  Image image;
  Ext4Fs fs;  // unmount before closing image
};

void read_data(Ext4Fs& fs, Endpoint& ep, const Request& req, bool link) {
  const auto id = link ? req.fs_readlink().id() : req.fs_read().id();
  const uint64_t offset = link ? 0 : req.fs_read().offset();
  const size_t limit = link ? ep.payload_max() : req.fs_read().size();
  DaveWireStatus st{};
  if (auto r = fs.inode_status(id, &st); !r) {
    ep.reply(req, kstatus_to_errno(r));
    return;
  }
  if ((st.mode & VFS_S_IFMT) != (link ? VFS_S_IFLNK : VFS_S_IFREG)) {
    ep.reply(req, -EINVAL);
    return;
  }
  const size_t available = offset < st.size ? st.size - offset : 0;
  const size_t count = std::min(available, std::min(limit, ep.payload_max()));
  static std::vector<uint8_t> buf;
  if (buf.size() < count) buf.resize(count);
  if (count) {
    auto r = fs.read_kernel(id, offset, buf.data(), count);
    if (!r || *r != count) {
      ep.reply(req, r ? -EIO : kerror_to_errno(r.error()));
      return;
    }
  }
  ep.reply_data(req, count, [&](uint8_t* dst) {
    if (count) memcpy(dst, buf.data(), count);
  });
}

void dispatch(Ext4Fs& fs, Endpoint& ep, const Request& req) {
  fs.set_caller(req.caller().uid(), req.caller().gid());
  switch (req.body_case()) {
    case Request::kFsLookupFieldNumber: {
      const auto& a = req.fs_lookup();
      auto id = fs.lookup_at(a.dir(), a.name());
      if (!id) ep.reply(req, kerror_to_errno(id.error()));
      else ep.reply(req, 0, [&](Reply& msg) { msg.mutable_fs_node()->set_id(*id); });
      return;
    }
    case Request::kFsStatFieldNumber: {
      DaveWireStatus st{};
      if (auto r = fs.inode_status(req.fs_stat().id(), &st); !r) {
        ep.reply(req, kstatus_to_errno(r));
        return;
      }
      ep.reply(req, 0, [&](Reply& msg) {
        auto* r = msg.mutable_fs_stat_result();
        r->set_ino(st.inode);
        r->set_mode(st.mode);
        r->set_size(st.size);
        r->set_nlink(st.hard_link_count);
        r->set_uid(st.uid);
        r->set_gid(st.gid);
        r->set_atime_ns(st.access_time_ns);
        r->set_mtime_ns(st.modification_time_ns);
        r->set_ctime_ns(st.status_change_time_ns);
      });
      return;
    }
    case Request::kFsStatfsFieldNumber: {
      DaveOsStatFs st{};
      if (auto r = fs.statfs(&st); !r) {
        ep.reply(req, kstatus_to_errno(r));
        return;
      }
      ep.reply(req, 0, [&](Reply& msg) {
        auto* r = msg.mutable_fs_statfs_result();
        r->set_bsize(st.bsize);
        r->set_blocks(st.blocks);
        r->set_bfree(st.bfree);
        r->set_bavail(st.bavail);
        r->set_files(st.files);
        r->set_ffree(st.ffree);
        r->set_fstype("ext4");
      });
      return;
    }
    case Request::kFsReadFieldNumber:
      read_data(fs, ep, req, false);
      return;
    case Request::kFsReadlinkFieldNumber:
      read_data(fs, ep, req, true);
      return;
    case Request::kFsReaddirFieldNumber: {
      const auto& a = req.fs_readdir();
      size_t offset = a.offset();
      DaveGuestDirEntry entry{};
      auto n = fs.readdir(a.dir(), &offset, &entry);
      if (!n) {
        ep.reply(req, kerror_to_errno(n.error()));
        return;
      }
      ep.reply(req, 0, [&](Reply& msg) {
        auto* r = msg.mutable_fs_dir_entry();
        r->set_valid(*n != 0);
        if (*n) {
          r->set_type(entry.type);
          r->set_next_offset(offset);
          r->set_name(std::string_view(entry.name));
        }
      });
      return;
    }
    case Request::kFsChildNameFieldNumber: {
      const auto& a = req.fs_child_name();
      char name[VFS_COMP_MAX + 1];
      auto n = fs.child_name(a.dir(), a.child(), name, sizeof(name));
      if (!n) ep.reply(req, kerror_to_errno(n.error()));
      else ep.reply(req, 0, [&](Reply& msg) {
        msg.mutable_fs_string()->set_value(std::string_view(name, *n));
      });
      return;
    }
    case Request::kFsCreateFieldNumber: {
      const auto& a = req.fs_create();
      auto id = fs.transact([&] {
        return fs.create_with_mode(a.dir(), a.name(), a.directory(), a.mode());
      });
      if (!id) ep.reply(req, kerror_to_errno(id.error()));
      else ep.reply(req, 0, [&](Reply& msg) { msg.mutable_fs_node()->set_id(*id); });
      return;
    }
    case Request::kFsWriteFieldNumber: {
      const auto& a = req.fs_write();
      auto n = fs.transact([&] {
        return fs.write_kernel(a.id(), a.offset(), ep.payload(), req.payload_size());
      });
      if (!n) ep.reply(req, kerror_to_errno(n.error()));
      else ep.reply_written(req, *n);
      return;
    }
    case Request::kFsTruncateFieldNumber: {
      const auto& a = req.fs_truncate();
      auto st = fs.transact([&] { return fs.truncate(a.id(), a.size()); });
      ep.reply(req, kstatus_to_errno(st));
      return;
    }
    case Request::kFsSetModeFieldNumber: {
      const auto& a = req.fs_set_mode();
      auto st = fs.transact([&] { return fs.set_mode(a.id(), a.mode()); });
      ep.reply(req, kstatus_to_errno(st));
      return;
    }
    case Request::kFsMutationFieldNumber: {
      const auto& a = req.fs_mutation();
      const auto op = static_cast<FsMutationOp>(a.op());
      const std::string_view payload{
          reinterpret_cast<const char*>(ep.payload()), req.payload_size()};
      if (op == FsMutationOp::Symlink) {
        auto id = fs.transact([&] {
          return fs.create_symlink_at(a.dir(), a.name(), payload);
        });
        if (!id) ep.reply(req, kerror_to_errno(id.error()));
        else ep.reply(req, 0, [&](Reply& msg) { msg.mutable_fs_node()->set_id(*id); });
        return;
      }
      auto st = fs.transact([&]() -> KStatus {
        switch (op) {
          case FsMutationOp::Unlink:
            return fs.unlink_at(a.dir(), a.name());
          case FsMutationOp::Hardlink:
            return fs.hardlink_at(a.dir(), a.name(), a.id());
          case FsMutationOp::Rename:
            return fs.rename_at(a.dir(), a.name(), a.to_dir(), payload);
          case FsMutationOp::SetOwner:
            return fs.set_owner(a.id(), a.uid(), a.gid(),
                                a.change_uid(), a.change_gid());
          case FsMutationOp::SetTimes:
            return fs.set_times(a.id(), a.atime_ns(), a.mtime_ns(),
                                a.change_atime(), a.change_mtime());
          default:
            return kerr(KError::Inval);
        }
      });
      ep.reply(req, kstatus_to_errno(st));
      return;
    }
    case Request::kFsSyncFieldNumber:
      ep.reply(req, kstatus_to_errno(fs.sync()));
      return;
    default:
      ep.reply(req, -ENOSYS);
  }
}
}  // namespace

int serve_ext4(int endpoint, int ready) {
  Endpoint ep(endpoint);
  if (!ep.ok()) return 1;
  std::unordered_map<uint64_t, std::unique_ptr<Mount>> mounts;
  if (ready >= 0) {
    if (write(ready, "1", 1) != 1) return 1;
    close(ready);
  } else {
    daveos::service::notify_ready();
  }
  while (const Request* req = ep.next()) {
    const auto oid = req->object_id();
    if (req->body_case() == Request::kCancelFieldNumber) continue;
    if (req->body_case() == Request::kReleaseFieldNumber) {
      mounts.erase(oid);
    } else if (req->body_case() == Request::kFsMountFieldNumber) {
      auto mount = std::make_unique<Mount>();
      int err = mount->image.claim(ep, req->request_id());
      if (!err) err = kstatus_to_errno(mount->fs.mount(mount->image));
      if (err) {
        mount.reset();
        ep.reply(*req, err);
        continue;
      }
      const auto root = mount->fs.root_id();
      mounts[oid] = std::move(mount);
      ep.reply(*req, 0, [root](Reply& msg) {
        msg.mutable_fs_mounted()->set_root_id(root);
      });
    } else {
      auto it = mounts.find(oid);
      if (it == mounts.end()) ep.reply(*req, -EBADF);
      else if (!it->second->image.begin_request(req->request_id())) ep.reply(*req, -EIO);
      else dispatch(it->second->fs, ep, *req);
    }
  }
  return 0;
}

#ifndef DAVEOS_EXT4_BOOT
int main() {
  return serve_ext4(daveos::service::kEndpointFd, -1);
}
#endif
