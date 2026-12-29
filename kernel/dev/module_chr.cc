/*
 * Character device registered by a loadable module. The module supplies
 * the read/write/ioctl callbacks; this object is the LoadedDevice the
 * file table holds, so the module does not have to subclass a kernel
 * C++ type. Each open file pins the module, not each descriptor: dup and
 * fork share the same file and its final release.
 */
#include "kmod_api.h"

#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "module.h"
#include "process.h"
#include "uaccess.h"

#include <new>
#include <stddef.h>
#include <stdint.h>

namespace {

KError error_from_module(long n) {
  if (n == -static_cast<long>(DAVEOS_ENOMEM)) {
    return KError::Nomem;
  }
  if (n == -static_cast<long>(DAVEOS_EFAULT)) {
    return KError::Fault;
  }
  if (n == -static_cast<long>(DAVEOS_ENOTSUP)) {
    return KError::Notsup;
  }
  if (n == -static_cast<long>(DAVEOS_ENXIO)) {
    return KError::Nxio;
  }
  if (n == -static_cast<long>(DAVEOS_EEXIST)) {
    return KError::Exist;
  }
  if (n == -static_cast<long>(DAVEOS_EAGAIN)) {
    return KError::Again;
  }
  return KError::Inval;
}

class ModuleChrDevice final : public LoadedDevice {
 public:
  ModuleChrDevice(uint32_t rdev, const char* name, const DaveosChrOps& ops,
                  Module* owner, bool privileged)
      : LoadedDevice(rdev, name, 0),
        ops_(ops),
        file_(ops.ctx),
        pos_(0),
        owner_(owner),
        privileged_(privileged),
        prototype_(true) {}

  ~ModuleChrDevice() override {
    if (prototype_) {
      return;
    }
    if (ops_.release != nullptr && file_ != nullptr) {
      ops_.release(file_);
    }
    ModuleTable::put(owner_);
  }

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override {
    if (!prototype_) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Inval);
    }
    if (privileged_ &&
        (Process::current == nullptr || Process::current->euid() != 0)) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Acces);
    }
    /* DevRegistry lookup through try_get is nonblocking under kernel_lock.
     * Pin before allocating or calling into code that may drop the lock. */
    if (!ModuleTable::try_get(owner_)) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Busy);
    }
    auto* inst = new (std::nothrow) ModuleChrDevice(*this, flags);
    if (inst == nullptr) {
      ModuleTable::put(owner_);
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    }
    if (inst->ops_.open != nullptr) {
      inst->file_ = inst->ops_.open(inst->ops_.ctx);
      if (inst->file_ == nullptr) {
        delete inst;
        return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
      }
    }
    return std::unique_ptr<LoadedDevice>(inst);
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override {
    return transfer(user_buf, len, false);
  }

  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override {
    return transfer(user_buf, len, true);
  }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override {
    if (ops_.ioctl == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    long n = ops_.ioctl(file_, req, static_cast<unsigned long long>(arg));
    if (n < 0) {
      return kerr_t<int64_t>(error_from_module(n));
    }
    return static_cast<int64_t>(n);
  }

  [[nodiscard]] KResult<int64_t> seek(int64_t offset, int whence) override {
    unsigned long long end = ops_.size != nullptr ? ops_.size(ops_.ctx) : 0;
    uint64_t base = 0;
    if (whence == 0) {
      if (offset < 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      pos_ = static_cast<uint64_t>(offset);
      return offset;
    }
    if (whence == 1) {
      base = pos_;
    } else if (whence == 2) {
      base = end;
    } else {
      return kerr_t<int64_t>(KError::Inval);
    }
    uint64_t neu = 0;
    if (offset >= 0) {
      uint64_t add = static_cast<uint64_t>(offset);
      if (base > UINT64_MAX - add) {
        return kerr_t<int64_t>(KError::Inval);
      }
      neu = base + add;
    } else {
      if (offset == INT64_MIN) {
        return kerr_t<int64_t>(KError::Inval);
      }
      uint64_t sub = static_cast<uint64_t>(-offset);
      if (sub > base) {
        return kerr_t<int64_t>(KError::Inval);
      }
      neu = base - sub;
    }
    if (neu > static_cast<uint64_t>(INT64_MAX)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    pos_ = neu;
    return static_cast<int64_t>(neu);
  }

 private:
  ModuleChrDevice(const ModuleChrDevice& proto, int flags)
      : LoadedDevice(proto.rdev_, proto.name_, flags),
        ops_(proto.ops_),
        file_(proto.ops_.ctx),
        pos_(0),
        owner_(proto.owner_),
        privileged_(proto.privileged_),
        prototype_(false) {}

  [[nodiscard]] KResult<int64_t> transfer(uintptr_t user_buf, size_t len,
                                          bool writing) {
    if ((writing ? ops_.write == nullptr : ops_.read == nullptr) ||
        user_buf == 0) {
      return kerr_t<int64_t>(KError::Fault);
    }
    size_t done = 0;
    uint8_t tmp[1024];
    while (done < len) {
      size_t n = len - done;
      if (n > sizeof(tmp)) {
        n = sizeof(tmp);
      }
      if (writing &&
          !UAccess::copyin(tmp, user_buf + done, n)) {
        if (done == 0) {
          return kerr_t<int64_t>(KError::Fault);
        }
        break;
      }
      long got = writing ? ops_.write(file_, tmp, n, pos_)
                         : ops_.read(file_, tmp, n, pos_);
      if (got < 0) {
        if (done > 0) {
          break;
        }
        return kerr_t<int64_t>(error_from_module(got));
      }
      if (got == 0) {
        break;
      }
      if (static_cast<size_t>(got) > n) {
        got = static_cast<long>(n);
      }
      if (!writing &&
          !UAccess::copyout(user_buf + done, tmp, static_cast<size_t>(got))) {
        if (done == 0) {
          return kerr_t<int64_t>(KError::Fault);
        }
        break;
      }
      pos_ += static_cast<uint64_t>(got);
      done += static_cast<size_t>(got);
      if (static_cast<size_t>(got) < n) {
        break;
      }
    }
    return static_cast<int64_t>(done);
  }

  DaveosChrOps ops_;
  void* file_;
  uint64_t pos_;
  Module* owner_;
  bool privileged_;
  bool prototype_;
};

int add_device(uint32_t rdev, const char* name, const DaveosChrOps* ops,
               bool privileged) {
  Module* owner = ModuleTable::lifecycle_owner();
  if (owner == nullptr || rdev == 0 || name == nullptr || name[0] == '\0' ||
      ops == nullptr) {
    return -1;
  }
  auto dev = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) ModuleChrDevice(rdev, name, *ops, owner, privileged));
  if (!dev) {
    return -1;
  }
  return DevRegistry::add(std::move(dev), owner) ? 0 : -1;
}

}  // namespace

extern "C" {

int daveos_chr_add(uint32_t rdev, const char* name, const DaveosChrOps* ops) {
  return add_device(rdev, name, ops, false);
}

int daveos_chr_add_privileged(uint32_t rdev, const char* name,
                              const DaveosChrOps* ops) {
  return add_device(rdev, name, ops, true);
}

void daveos_chr_remove(uint32_t rdev) {
  if (Module* owner = ModuleTable::lifecycle_owner()) {
    DevRegistry::remove(rdev, owner);
  }
}

}  // extern "C"
