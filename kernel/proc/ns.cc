#include "ns.h"

#include "cgroup.h"
#include "daveos_syscalls.h"
#include "device.h"
#include "file.h"
#include "process.h"
#include "uaccess.h"
#include "vfs.h"

#include <stdio.h>
#include <string.h>

#include <array>
#include <charconv>
#include <new>
#include <string>
#include <utility>

namespace {

constexpr std::array<NsType, 8> kAllTypes = {
    NsType::Mount, NsType::Uts,    NsType::Ipc,  NsType::Pid,
    NsType::Net,   NsType::User,   NsType::Cgroup, NsType::Time,
};

std::unique_ptr<NsProxy> g_init;
uint64_t g_next_inum = 4026532000ull;
bool g_ready = false;
NetNamespace* g_rx_net = nullptr;

uint64_t alloc_inum() { return g_next_inum++; }

KStatus set_uts_field(char* dst, size_t cap, std::string_view name) {
  if (name.empty() || name.size() + 1 > cap) {
    return kerr(KError::Inval);
  }
  for (char c : name) {
    if (c < 0x20 || c == 0x7f || c == '/') {
      return kerr(KError::Inval);
    }
  }
  memset(dst, 0, cap);
  memcpy(dst, name.data(), name.size());
  return kok();
}

bool capable_ns(uint64_t flags) {
  Process* p = Process::current;
  if (p == nullptr) {
    return false;
  }
  const uint64_t without_user = flags & ~kCloneNewUser;
  if (without_user == 0) {
    return true;
  }
  if (p->euid() == 0) {
    return true;
  }
  UserNamespace* user = Ns::current_user();
  return user != nullptr && user->parent() != nullptr &&
         user->map_uid_out(p->euid()) == 0;
}

}  // namespace

Namespace::Namespace(NsType type, uint64_t inum, KRefPtr<Namespace> parent,
                     uint32_t owner_uid)
    : type_(type),
      inum_(inum),
      owner_uid_(owner_uid),
      parent_(std::move(parent)) {}

void Namespace::ref() { refs_++; }

void Namespace::put() {
  if (refs_ <= 0) {
    return;
  }
  refs_--;
  if (refs_ == 0) {
    if (type_ == NsType::Mount) {
      vfs.drop_mounts(static_cast<MountNamespace*>(this));
    }
    delete this;
  }
}

uint64_t Namespace::clone_flag() const {
  switch (type_) {
    case NsType::Mount:
      return kCloneNewNs;
    case NsType::Uts:
      return kCloneNewUts;
    case NsType::Ipc:
      return kCloneNewIpc;
    case NsType::Pid:
      return kCloneNewPid;
    case NsType::Net:
      return kCloneNewNet;
    case NsType::User:
      return kCloneNewUser;
    case NsType::Cgroup:
      return kCloneNewCgroup;
    case NsType::Time:
      return kCloneNewTime;
  }
  return 0;
}

const char* Namespace::type_name() const { return Ns::name_of(type_); }

UtsNamespace::UtsNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                           uint32_t owner_uid)
    : Namespace(NsType::Uts, inum, std::move(parent), owner_uid) {
  memcpy(nodename_, "daveos", 7);
  memcpy(domainname_, "(none)", 7);
}

KRefPtr<UtsNamespace> UtsNamespace::create_initial() {
  auto* ns = new (std::nothrow) UtsNamespace(kNsInumUts, {}, 0);
  return ns != nullptr ? KRefPtr<UtsNamespace>::adopt(ns)
                       : KRefPtr<UtsNamespace>{};
}

KRefPtr<UtsNamespace> UtsNamespace::clone_from(const UtsNamespace& src,
                                               uint32_t owner_uid) {
  auto* ns = new (std::nothrow)
      UtsNamespace(alloc_inum(), KRefPtr<Namespace>::share(
                                     const_cast<UtsNamespace*>(&src)),
                   owner_uid);
  if (ns == nullptr) {
    return {};
  }
  memcpy(ns->nodename_, src.nodename_, sizeof(ns->nodename_));
  memcpy(ns->domainname_, src.domainname_, sizeof(ns->domainname_));
  return KRefPtr<UtsNamespace>::adopt(ns);
}

KStatus UtsNamespace::set_nodename(std::string_view name) {
  return set_uts_field(nodename_, sizeof(nodename_), name);
}

KStatus UtsNamespace::set_domainname(std::string_view name) {
  return set_uts_field(domainname_, sizeof(domainname_), name);
}

std::optional<uint32_t> IdMap::to_host(uint32_t ns_id) const {
  for (const Extent& e : extents_) {
    if (ns_id >= e.ns_id && ns_id - e.ns_id < e.count) {
      return e.host_id + (ns_id - e.ns_id);
    }
  }
  return std::nullopt;
}

std::optional<uint32_t> IdMap::to_ns(uint32_t host_id) const {
  for (const Extent& e : extents_) {
    if (host_id >= e.host_id && host_id - e.host_id < e.count) {
      return e.ns_id + (host_id - e.host_id);
    }
  }
  return std::nullopt;
}

void IdMap::map_root(uint32_t host_id) {
  extents_.clear();
  extents_.push_back(Extent{0, host_id, 1});
}

KStatus IdMap::write(std::string_view text) {
  if (!extents_.empty()) {
    return kerr(KError::Perm);
  }
  std::vector<Extent> parsed;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && (text[i] == ' ' || text[i] == '\n' ||
                               text[i] == '\t')) {
      i++;
    }
    if (i >= text.size()) {
      break;
    }
    uint32_t vals[3]{};
    for (uint32_t& v : vals) {
      while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) {
        i++;
      }
      const char* begin = text.data() + i;
      const char* end = text.data() + text.size();
      auto [ptr, ec] = std::from_chars(begin, end, v);
      if (ec != std::errc{} || ptr == begin) {
        return kerr(KError::Inval);
      }
      i = static_cast<size_t>(ptr - text.data());
    }
    if (vals[2] == 0) {
      return kerr(KError::Inval);
    }
    parsed.push_back(Extent{vals[0], vals[1], vals[2]});
    if (parsed.size() > 5) {
      return kerr(KError::Inval);
    }
  }
  if (parsed.empty()) {
    return kerr(KError::Inval);
  }
  extents_ = std::move(parsed);
  return kok();
}

size_t IdMap::format(char* buf, size_t buflen) const {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  buf[0] = '\0';
  for (const Extent& e : extents_) {
    char line[64];
    int n = snprintf(line, sizeof(line), "%u %u %u\n", e.ns_id, e.host_id,
                     e.count);
    if (n < 0) {
      break;
    }
    size_t take = static_cast<size_t>(n);
    if (used + take >= buflen) {
      take = buflen - 1 - used;
    }
    memcpy(buf + used, line, take);
    used += take;
    buf[used] = '\0';
    if (used + 1 >= buflen) {
      break;
    }
  }
  return used;
}

UserNamespace::UserNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                             uint32_t owner_uid)
    : Namespace(NsType::User, inum, std::move(parent), owner_uid) {}

KRefPtr<UserNamespace> UserNamespace::create_initial() {
  auto* ns = new (std::nothrow) UserNamespace(kNsInumUser, {}, 0);
  if (ns == nullptr) {
    return {};
  }
  (void)ns->uid_map_.write("0 0 4294967295");
  (void)ns->gid_map_.write("0 0 4294967295");
  return KRefPtr<UserNamespace>::adopt(ns);
}

KRefPtr<UserNamespace> UserNamespace::create_child(UserNamespace* parent,
                                                   uint32_t owner_uid) {
  auto* ns = new (std::nothrow) UserNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid);
  return ns != nullptr ? KRefPtr<UserNamespace>::adopt(ns)
                       : KRefPtr<UserNamespace>{};
}

uint32_t UserNamespace::map_uid_out(uint32_t host_uid) const {
  if (parent() == nullptr) {
    return host_uid;
  }
  if (auto mapped = uid_map_.to_ns(host_uid)) {
    return *mapped;
  }
  return 65534;
}

uint32_t UserNamespace::map_gid_out(uint32_t host_gid) const {
  if (parent() == nullptr) {
    return host_gid;
  }
  if (auto mapped = gid_map_.to_ns(host_gid)) {
    return *mapped;
  }
  return 65534;
}

std::optional<uint32_t> UserNamespace::map_uid_in(uint32_t ns_uid) const {
  if (parent() == nullptr) {
    return ns_uid;
  }
  return uid_map_.to_host(ns_uid);
}

std::optional<uint32_t> UserNamespace::map_gid_in(uint32_t ns_gid) const {
  if (parent() == nullptr) {
    return ns_gid;
  }
  return gid_map_.to_host(ns_gid);
}

PidNamespace::PidNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                           uint32_t owner_uid, uint32_t level)
    : Namespace(NsType::Pid, inum, std::move(parent), owner_uid),
      level_(level) {}

KRefPtr<PidNamespace> PidNamespace::create_initial() {
  auto* ns = new (std::nothrow) PidNamespace(kNsInumPid, {}, 0, 0);
  return ns != nullptr ? KRefPtr<PidNamespace>::adopt(ns)
                       : KRefPtr<PidNamespace>{};
}

KRefPtr<PidNamespace> PidNamespace::create_child(PidNamespace* parent,
                                                 uint32_t owner_uid) {
  const uint32_t level = parent != nullptr ? parent->level() + 1 : 1;
  auto* ns = new (std::nothrow) PidNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid, level);
  return ns != nullptr ? KRefPtr<PidNamespace>::adopt(ns)
                       : KRefPtr<PidNamespace>{};
}

uint32_t PidNamespace::alloc_pid() { return next_pid_++; }

IpcNamespace::IpcNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                           uint32_t owner_uid)
    : Namespace(NsType::Ipc, inum, std::move(parent), owner_uid) {}

KRefPtr<IpcNamespace> IpcNamespace::create_initial() {
  auto* ns = new (std::nothrow) IpcNamespace(kNsInumIpc, {}, 0);
  return ns != nullptr ? KRefPtr<IpcNamespace>::adopt(ns)
                       : KRefPtr<IpcNamespace>{};
}

KRefPtr<IpcNamespace> IpcNamespace::create_child(IpcNamespace* parent,
                                                 uint32_t owner_uid) {
  auto* ns = new (std::nothrow) IpcNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid);
  return ns != nullptr ? KRefPtr<IpcNamespace>::adopt(ns)
                       : KRefPtr<IpcNamespace>{};
}

NetNamespace::NetNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                           uint32_t owner_uid)
    : Namespace(NsType::Net, inum, std::move(parent), owner_uid) {}

KRefPtr<NetNamespace> NetNamespace::create_initial() {
  auto* ns = new (std::nothrow) NetNamespace(kNsInumNet, {}, 0);
  return ns != nullptr ? KRefPtr<NetNamespace>::adopt(ns)
                       : KRefPtr<NetNamespace>{};
}

KRefPtr<NetNamespace> NetNamespace::create_child(NetNamespace* parent,
                                                 uint32_t owner_uid) {
  auto* ns = new (std::nothrow) NetNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid);
  return ns != nullptr ? KRefPtr<NetNamespace>::adopt(ns)
                       : KRefPtr<NetNamespace>{};
}

MountNamespace::MountNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                               uint32_t owner_uid)
    : Namespace(NsType::Mount, inum, std::move(parent), owner_uid) {}

KRefPtr<MountNamespace> MountNamespace::create_initial() {
  auto* ns = new (std::nothrow) MountNamespace(kNsInumMnt, {}, 0);
  return ns != nullptr ? KRefPtr<MountNamespace>::adopt(ns)
                       : KRefPtr<MountNamespace>{};
}

KRefPtr<MountNamespace> MountNamespace::create_child(MountNamespace* parent,
                                                     uint32_t owner_uid) {
  auto* ns = new (std::nothrow) MountNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid);
  return ns != nullptr ? KRefPtr<MountNamespace>::adopt(ns)
                       : KRefPtr<MountNamespace>{};
}

CgroupNamespace::CgroupNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                                 uint32_t owner_uid, Cgroup* root)
    : Namespace(NsType::Cgroup, inum, std::move(parent), owner_uid),
      root_(root) {}

KRefPtr<CgroupNamespace> CgroupNamespace::create_initial() {
  auto* ns = new (std::nothrow) CgroupNamespace(kNsInumCgroup, {}, 0, nullptr);
  return ns != nullptr ? KRefPtr<CgroupNamespace>::adopt(ns)
                       : KRefPtr<CgroupNamespace>{};
}

KRefPtr<CgroupNamespace> CgroupNamespace::create_child(CgroupNamespace* parent,
                                                       Cgroup* root,
                                                       uint32_t owner_uid) {
  auto* ns = new (std::nothrow) CgroupNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid, root);
  return ns != nullptr ? KRefPtr<CgroupNamespace>::adopt(ns)
                       : KRefPtr<CgroupNamespace>{};
}

TimeNamespace::TimeNamespace(uint64_t inum, KRefPtr<Namespace> parent,
                             uint32_t owner_uid)
    : Namespace(NsType::Time, inum, std::move(parent), owner_uid) {}

KRefPtr<TimeNamespace> TimeNamespace::create_initial() {
  auto* ns = new (std::nothrow) TimeNamespace(kNsInumTime, {}, 0);
  return ns != nullptr ? KRefPtr<TimeNamespace>::adopt(ns)
                       : KRefPtr<TimeNamespace>{};
}

KRefPtr<TimeNamespace> TimeNamespace::create_child(TimeNamespace* parent,
                                                   uint32_t owner_uid) {
  auto* ns = new (std::nothrow) TimeNamespace(
      alloc_inum(),
      parent != nullptr ? KRefPtr<Namespace>::share(parent) : KRefPtr<Namespace>{},
      owner_uid);
  if (ns == nullptr) {
    return {};
  }
  if (parent != nullptr) {
    ns->monotonic_offset_ns_ = parent->monotonic_offset_ns();
    ns->boottime_offset_ns_ = parent->boottime_offset_ns();
  }
  return KRefPtr<TimeNamespace>::adopt(ns);
}

KStatus TimeNamespace::set_offsets(int64_t monotonic_ns, int64_t boottime_ns) {
  monotonic_offset_ns_ = monotonic_ns;
  boottime_offset_ns_ = boottime_ns;
  return kok();
}

size_t TimeNamespace::format(char* buf, size_t buflen) const {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  int n = snprintf(buf, buflen, "monotonic %lld 0\nboottime %lld 0\n",
                   static_cast<long long>(monotonic_offset_ns_ / 1000000000ll),
                   static_cast<long long>(boottime_offset_ns_ / 1000000000ll));
  return n < 0 ? 0 : static_cast<size_t>(n);
}

std::unique_ptr<NsProxy> NsProxy::initial() {
  auto proxy = std::unique_ptr<NsProxy>(new (std::nothrow) NsProxy{});
  if (!proxy) {
    return nullptr;
  }
  proxy->mnt = MountNamespace::create_initial();
  proxy->uts = UtsNamespace::create_initial();
  proxy->ipc = IpcNamespace::create_initial();
  proxy->pid = PidNamespace::create_initial();
  proxy->pid_for_children = proxy->pid;
  proxy->net = NetNamespace::create_initial();
  proxy->user = UserNamespace::create_initial();
  proxy->cgroup = CgroupNamespace::create_initial();
  proxy->time = TimeNamespace::create_initial();
  proxy->time_for_children = proxy->time;
  if (!proxy->mnt || !proxy->uts || !proxy->ipc || !proxy->pid || !proxy->net ||
      !proxy->user || !proxy->cgroup || !proxy->time) {
    return nullptr;
  }
  return proxy;
}

NsProxy NsProxy::share_from(const NsProxy& src) {
  NsProxy proxy;
  proxy.mnt = src.mnt;
  proxy.uts = src.uts;
  proxy.ipc = src.ipc;
  proxy.pid = src.pid;
  proxy.pid_for_children = src.pid_for_children;
  proxy.net = src.net;
  proxy.user = src.user;
  proxy.cgroup = src.cgroup;
  proxy.time = src.time;
  proxy.time_for_children = src.time_for_children;
  return proxy;
}

KRefPtr<Namespace> NsProxy::get(NsType type) const {
  switch (type) {
    case NsType::Mount:
      return KRefPtr<Namespace>::share(mnt.get());
    case NsType::Uts:
      return KRefPtr<Namespace>::share(uts.get());
    case NsType::Ipc:
      return KRefPtr<Namespace>::share(ipc.get());
    case NsType::Pid:
      return KRefPtr<Namespace>::share(pid.get());
    case NsType::Net:
      return KRefPtr<Namespace>::share(net.get());
    case NsType::User:
      return KRefPtr<Namespace>::share(user.get());
    case NsType::Cgroup:
      return KRefPtr<Namespace>::share(cgroup.get());
    case NsType::Time:
      return KRefPtr<Namespace>::share(time.get());
  }
  return {};
}

KStatus NsProxy::replace(NsType type, KRefPtr<Namespace> ns) {
  if (!ns || ns->type() != type) {
    return kerr(KError::Inval);
  }
  switch (type) {
    case NsType::Mount:
      mnt = KRefPtr<MountNamespace>::share(
          static_cast<MountNamespace*>(ns.get()));
      return kok();
    case NsType::Uts:
      uts = KRefPtr<UtsNamespace>::share(static_cast<UtsNamespace*>(ns.get()));
      return kok();
    case NsType::Ipc:
      ipc = KRefPtr<IpcNamespace>::share(static_cast<IpcNamespace*>(ns.get()));
      return kok();
    case NsType::Pid:
      pid_for_children = KRefPtr<PidNamespace>::share(
          static_cast<PidNamespace*>(ns.get()));
      return kok();
    case NsType::Net:
      net = KRefPtr<NetNamespace>::share(static_cast<NetNamespace*>(ns.get()));
      return kok();
    case NsType::User:
      user =
          KRefPtr<UserNamespace>::share(static_cast<UserNamespace*>(ns.get()));
      return kok();
    case NsType::Cgroup:
      cgroup = KRefPtr<CgroupNamespace>::share(
          static_cast<CgroupNamespace*>(ns.get()));
      return kok();
    case NsType::Time:
      time_for_children = KRefPtr<TimeNamespace>::share(
          static_cast<TimeNamespace*>(ns.get()));
      return kok();
  }
  return kerr(KError::Inval);
}

class NsDevice : public Device {
 public:
  explicit NsDevice(KRefPtr<Namespace> ns) : ns_(std::move(ns)) {}

  [[nodiscard]] Namespace* ns() const { return ns_.get(); }
  [[nodiscard]] Namespace* as_ns() override { return ns_.get(); }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override {
    return Ns::ioctl(ns_.get(), req, arg);
  }

  [[nodiscard]] uint32_t mode() const override { return VFS_S_IFREG | 0444; }

 private:
  KRefPtr<Namespace> ns_;
};

namespace Ns {

void init() {
  if (g_ready) {
    return;
  }
  g_init = NsProxy::initial();
  g_ready = g_init != nullptr;
}

NsProxy* current() {
  if (Process::current != nullptr && Process::current->ns_.attached()) {
    return &Process::current->ns_;
  }
  return g_init.get();
}

NsProxy* of(const Process* p) {
  if (p != nullptr && p->ns_.attached()) {
    return const_cast<NsProxy*>(&p->ns_);
  }
  return g_init.get();
}

MountNamespace* current_mnt() {
  NsProxy* p = current();
  return p != nullptr ? p->mnt.get() : nullptr;
}

UtsNamespace* current_uts() {
  NsProxy* p = current();
  return p != nullptr ? p->uts.get() : nullptr;
}

IpcNamespace* current_ipc() {
  NsProxy* p = current();
  return p != nullptr ? p->ipc.get() : nullptr;
}

PidNamespace* current_pid() {
  NsProxy* p = current();
  return p != nullptr ? p->pid.get() : nullptr;
}

NetNamespace* current_net() {
  NsProxy* p = current();
  return p != nullptr ? p->net.get() : nullptr;
}

UserNamespace* current_user() {
  NsProxy* p = current();
  return p != nullptr ? p->user.get() : nullptr;
}

CgroupNamespace* current_cgroup() {
  NsProxy* p = current();
  return p != nullptr ? p->cgroup.get() : nullptr;
}

TimeNamespace* current_time() {
  NsProxy* p = current();
  return p != nullptr ? p->time.get() : nullptr;
}

NetNamespace* init_net() {
  return g_init ? g_init->net.get() : nullptr;
}

MountNamespace* init_mnt() {
  return g_init ? g_init->mnt.get() : nullptr;
}

NetNamespace* rx_net() {
  if (g_rx_net != nullptr) {
    return g_rx_net;
  }
  return init_net();
}

RxNetGuard::RxNetGuard(NetNamespace* ns) : prev_(g_rx_net) { g_rx_net = ns; }

RxNetGuard::~RxNetGuard() { g_rx_net = prev_; }

KStatus attach_initial(Process* p) {
  if (p == nullptr) {
    return kerr(KError::Inval);
  }
  init();
  if (!g_init) {
    return kerr(KError::Nomem);
  }
  p->ns_ = NsProxy::share_from(*g_init);
  if (!p->ns_.attached()) {
    return kerr(KError::Nomem);
  }
  p->clear_pid_links();
  if (!p->add_pid_link(PidLink{p->ns_.pid.get(), p->id})) {
    return kerr(KError::Nomem);
  }
  return kok();
}

static KStatus install_new(Process* p, uint64_t flags) {
  if (p == nullptr || !p->ns_.attached()) {
    return kerr(KError::Inval);
  }
  const uint32_t owner = p->euid();
  NsProxy& ns = p->ns_;

  if ((flags & kCloneNewUser) != 0) {
    auto child = UserNamespace::create_child(ns.user.get(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.user = std::move(child);
    p->cap_eff_ = kCapAllBits;
    p->cap_perm_ = kCapAllBits;
  }
  if ((flags & kCloneNewNs) != 0) {
    MountNamespace* old = ns.mnt.get();
    auto child = MountNamespace::create_child(old, owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    if (auto st = vfs.clone_mounts(old, child.get()); !st) {
      return st;
    }
    ns.mnt = std::move(child);
  }
  if ((flags & kCloneNewUts) != 0) {
    auto child = UtsNamespace::clone_from(*ns.uts, owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.uts = std::move(child);
  }
  if ((flags & kCloneNewIpc) != 0) {
    auto child = IpcNamespace::create_child(ns.ipc.get(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.ipc = std::move(child);
  }
  if ((flags & kCloneNewNet) != 0) {
    auto child = NetNamespace::create_child(ns.net.get(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.net = std::move(child);
  }
  if ((flags & kCloneNewCgroup) != 0) {
    auto child =
        CgroupNamespace::create_child(ns.cgroup.get(), p->cgroup(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.cgroup = std::move(child);
  }
  if ((flags & kCloneNewTime) != 0) {
    auto child = TimeNamespace::create_child(ns.time.get(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.time = std::move(child);
    ns.time_for_children = ns.time;
  }
  if ((flags & kCloneNewPid) != 0) {
    auto child = PidNamespace::create_child(ns.pid.get(), owner);
    if (!child) {
      return kerr(KError::Nomem);
    }
    ns.pid_for_children = std::move(child);
  }
  return kok();
}

KStatus clone_into(Process* child, const Process* parent, uint64_t flags) {
  if (child == nullptr || parent == nullptr || !parent->ns_.attached()) {
    return kerr(KError::Inval);
  }
  child->ns_ = NsProxy::share_from(parent->ns_);
  if (!child->ns_.attached()) {
    return kerr(KError::Nomem);
  }
  child->ns_.pid = parent->ns_.pid_for_children;
  child->ns_.time = parent->ns_.time_for_children;

  if ((flags & kNsCloneMask) != 0) {
    if (!capable_ns(flags)) {
      return kerr(KError::Perm);
    }
    if (auto st = install_new(child, flags); !st) {
      return st;
    }
    if ((flags & kCloneNewPid) != 0) {
      child->ns_.pid = child->ns_.pid_for_children;
    }
  }

  child->clear_pid_links();
  PidNamespace* leaf = child->ns_.pid.get();
  const bool born_in_new = (flags & kCloneNewPid) != 0;
  for (PidNamespace* ns = leaf; ns != nullptr;
       ns = static_cast<PidNamespace*>(ns->parent())) {
    uint32_t pid = 0;
    if (ns == g_init->pid.get()) {
      pid = child->id;
    } else if (ns == leaf && born_in_new) {
      pid = 1;
      (void)ns->alloc_pid();
    } else {
      pid = ns->alloc_pid();
    }
    if (!child->add_pid_link(PidLink{ns, pid})) {
      return kerr(KError::Nomem);
    }
  }
  return kok();
}

void drop(Process* p) {
  if (p == nullptr) {
    return;
  }
  p->clear_pid_links();
  p->ns_ = NsProxy{};
}

KStatus unshare(uint64_t flags) {
  Process* p = Process::current;
  if (p == nullptr || !p->ns_.attached()) {
    return kerr(KError::Inval);
  }
  if ((flags & ~kNsCloneMask) != 0) {
    return kerr(KError::Inval);
  }
  if (flags == 0) {
    return kok();
  }
  if (!capable_ns(flags)) {
    return kerr(KError::Perm);
  }
  if ((flags & kCloneNewPid) != 0 && p->live_threads > 1) {
    return kerr(KError::Inval);
  }
  return install_new(p, flags);
}

KStatus setns(int fd, int nstype) {
  Process* p = Process::current;
  if (p == nullptr || !p->ns_.attached()) {
    return kerr(KError::Inval);
  }
  File* file = p->fds.file(fd);
  Namespace* ns = from_file(file);
  if (ns == nullptr) {
    return kerr(KError::Badf);
  }
  if (nstype != 0 && static_cast<uint64_t>(nstype) != ns->clone_flag()) {
    return kerr(KError::Inval);
  }
  if (!capable_ns(ns->clone_flag())) {
    return kerr(KError::Perm);
  }
  if (ns->type() == NsType::Mount && p->live_threads > 1) {
    return kerr(KError::Inval);
  }
  KRefPtr<Namespace> held = KRefPtr<Namespace>::share(ns);
  if (ns->type() == NsType::Mount) {
    /* Joining a mount ns does not copy mounts; the target already owns them. */
  }
  return p->ns_.replace(ns->type(), std::move(held));
}

uint32_t pid_in(const Process* p, const PidNamespace* ns) {
  if (p == nullptr || ns == nullptr) {
    return 0;
  }
  for (const PidLink& link : p->pid_links()) {
    if (link.ns == ns) {
      return link.pid;
    }
  }
  return 0;
}

uint32_t visible_pid(const Process* p) {
  const uint32_t pid = pid_in(p, current_pid());
  return pid != 0 ? pid : (p != nullptr ? p->id : 0);
}

Process* find_visible(uint32_t ns_pid) {
  if (ns_pid == 0) {
    return nullptr;
  }
  PidNamespace* ns = current_pid();
  for (size_t i = 1; i <= Process::pid_slots(); i++) {
    Process* p = Process::find(static_cast<uint32_t>(i));
    if (p != nullptr && pid_in(p, ns) == ns_pid) {
      return p;
    }
  }
  return nullptr;
}

bool visible_in_current_pidns(const Process* p) {
  return pid_in(p, current_pid()) != 0;
}

uint32_t map_uid_out(const Process* p, uint32_t host_uid) {
  UserNamespace* user = of(p) != nullptr ? of(p)->user.get() : nullptr;
  return user != nullptr ? user->map_uid_out(host_uid) : host_uid;
}

uint32_t map_gid_out(const Process* p, uint32_t host_gid) {
  UserNamespace* user = of(p) != nullptr ? of(p)->user.get() : nullptr;
  return user != nullptr ? user->map_gid_out(host_gid) : host_gid;
}

uint64_t apply_monotonic(uint64_t ns) {
  TimeNamespace* time = current_time();
  if (time == nullptr) {
    return ns;
  }
  const int64_t off = time->monotonic_offset_ns();
  if (off >= 0) {
    return ns + static_cast<uint64_t>(off);
  }
  const uint64_t sub = static_cast<uint64_t>(-off);
  return ns > sub ? ns - sub : 0;
}

uint64_t apply_boottime(uint64_t ns) {
  TimeNamespace* time = current_time();
  if (time == nullptr) {
    return ns;
  }
  const int64_t off = time->boottime_offset_ns();
  if (off >= 0) {
    return ns + static_cast<uint64_t>(off);
  }
  const uint64_t sub = static_cast<uint64_t>(-off);
  return ns > sub ? ns - sub : 0;
}

size_t format_link(const Process* p, NsType type, char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  auto ns = namespace_of(p, type);
  if (!ns) {
    buf[0] = '\0';
    return 0;
  }
  int n = snprintf(buf, buflen, "%s:[%llu]", name_of(type),
                   static_cast<unsigned long long>(ns->inum()));
  return n < 0 ? 0 : static_cast<size_t>(n);
}

KRefPtr<Namespace> namespace_of(const Process* p, NsType type) {
  NsProxy* proxy = of(p);
  return proxy != nullptr ? proxy->get(type) : KRefPtr<Namespace>{};
}

std::optional<NsType> type_from_name(std::string_view name) {
  if (name == "mnt") {
    return NsType::Mount;
  }
  if (name == "uts") {
    return NsType::Uts;
  }
  if (name == "ipc") {
    return NsType::Ipc;
  }
  if (name == "pid") {
    return NsType::Pid;
  }
  if (name == "net") {
    return NsType::Net;
  }
  if (name == "user") {
    return NsType::User;
  }
  if (name == "cgroup") {
    return NsType::Cgroup;
  }
  if (name == "time") {
    return NsType::Time;
  }
  return std::nullopt;
}

const char* name_of(NsType type) {
  switch (type) {
    case NsType::Mount:
      return "mnt";
    case NsType::Uts:
      return "uts";
    case NsType::Ipc:
      return "ipc";
    case NsType::Pid:
      return "pid";
    case NsType::Net:
      return "net";
    case NsType::User:
      return "user";
    case NsType::Cgroup:
      return "cgroup";
    case NsType::Time:
      return "time";
  }
  return "ns";
}

std::span<const NsType> all_types() { return kAllTypes; }

KRefPtr<File> open_file(KRefPtr<Namespace> ns, int flags) {
  if (!ns) {
    return {};
  }
  auto dev = std::unique_ptr<Device>(new (std::nothrow) NsDevice(std::move(ns)));
  if (!dev) {
    return {};
  }
  return File::adopt_device(std::move(dev), flags);
}

Namespace* from_file(File* file) {
  if (file == nullptr || file->device() == nullptr) {
    return nullptr;
  }
  return file->device()->as_ns();
}

int64_t ioctl(Namespace* ns, unsigned long req, uintptr_t arg) {
  if (ns == nullptr) {
    return -DAVEOS_EBADF;
  }
  if (req == kNsIoctlGetNstype) {
    return static_cast<int64_t>(ns->clone_flag());
  }
  if (req == kNsIoctlGetOwnerUid) {
    uint32_t uid = ns->owner_uid();
    if (arg == 0 || !UAccess::copyout(arg, &uid, sizeof(uid))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  return -DAVEOS_ENOTTY;
}

}  // namespace Ns

static_assert(IntrusiveRefCounted<Namespace>);
