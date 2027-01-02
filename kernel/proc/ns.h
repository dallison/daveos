#pragma once

#include "kref.h"
#include "kresult.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

class Process;
class Cgroup;
class File;
class MountNamespace;
class UtsNamespace;
class IpcNamespace;
class PidNamespace;
class NetNamespace;
class UserNamespace;
class CgroupNamespace;
class TimeNamespace;
class Namespace;
struct InetAddr;

/* Linux clone/unshare/setns flags. CLONE_NEWTIME is clone3/unshare only. */
inline constexpr uint64_t kCloneNewNs = 0x00020000ull;
inline constexpr uint64_t kCloneNewCgroup = 0x02000000ull;
inline constexpr uint64_t kCloneNewUts = 0x04000000ull;
inline constexpr uint64_t kCloneNewIpc = 0x08000000ull;
inline constexpr uint64_t kCloneNewUser = 0x10000000ull;
inline constexpr uint64_t kCloneNewPid = 0x20000000ull;
inline constexpr uint64_t kCloneNewNet = 0x40000000ull;
inline constexpr uint64_t kCloneNewTime = 0x00000080ull;
inline constexpr uint64_t kNsCloneMask = kCloneNewNs | kCloneNewCgroup |
                                         kCloneNewUts | kCloneNewIpc |
                                         kCloneNewUser | kCloneNewPid |
                                         kCloneNewNet | kCloneNewTime;

inline constexpr uint64_t kNsInumMnt = 4026531840ull;
inline constexpr uint64_t kNsInumUts = 4026531838ull;
inline constexpr uint64_t kNsInumIpc = 4026531839ull;
inline constexpr uint64_t kNsInumPid = 4026531836ull;
inline constexpr uint64_t kNsInumNet = 4026531992ull;
inline constexpr uint64_t kNsInumUser = 4026531837ull;
inline constexpr uint64_t kNsInumCgroup = 4026531835ull;
inline constexpr uint64_t kNsInumTime = 4026531834ull;

inline constexpr unsigned long kNsIoctlGetNstype = 0xb703;
inline constexpr unsigned long kNsIoctlGetOwnerUid = 0xb704;
inline constexpr unsigned long kNsIoctlGetParent = 0xb702;

enum class NsType : uint8_t {
  Mount = 0,
  Uts = 1,
  Ipc = 2,
  Pid = 3,
  Net = 4,
  User = 5,
  Cgroup = 6,
  Time = 7,
};

struct PidLink {
  PidNamespace* ns = nullptr; /* non-owning; Process holds the leaf ns */
  uint32_t pid = 0;
};

inline constexpr size_t kMaxPidNsDepth = 32;

// Unix credentials can outlive the sender. Record namespace inode numbers
// (not pointers or a reusable host PID) alongside its nested PID values.
struct SocketCredentials {
  uint32_t pid = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint64_t namespaces[kMaxPidNsDepth]{};
  uint32_t pids[kMaxPidNsDepth]{};

  [[nodiscard]] static SocketCredentials capture(const Process* p, bool effective);
  [[nodiscard]] uint32_t visible_pid() const;
  bool operator==(const SocketCredentials&) const = default;
};

/*
 * Intrusive namespace object. Processes and open ns files share ownership
 * through KRefPtr; the last put() destroys the namespace.
 */
class Namespace {
 public:
  virtual ~Namespace() = default;

  void ref();
  void put();

  [[nodiscard]] NsType type() const { return type_; }
  [[nodiscard]] uint64_t inum() const { return inum_; }
  [[nodiscard]] uint64_t clone_flag() const;
  [[nodiscard]] const char* type_name() const;
  [[nodiscard]] Namespace* parent() const { return parent_.get(); }
  [[nodiscard]] uint32_t owner_uid() const { return owner_uid_; }
  [[nodiscard]] UserNamespace* owner_user() const;
  void set_owner_user(UserNamespace* owner);

 protected:
  Namespace(NsType type, uint64_t inum, KRefPtr<Namespace> parent,
            uint32_t owner_uid);

  NsType type_ = NsType::Mount;
  uint64_t inum_ = 0;
  uint32_t owner_uid_ = 0;
  int refs_ = 1;
  KRefPtr<Namespace> parent_;
  KRefPtr<Namespace> owner_user_;
};

class UtsNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<UtsNamespace> create_initial();
  [[nodiscard]] static KRefPtr<UtsNamespace> clone_from(
      const UtsNamespace& src, uint32_t owner_uid);

  [[nodiscard]] const char* nodename() const { return nodename_; }
  [[nodiscard]] const char* domainname() const { return domainname_; }
  [[nodiscard]] KStatus set_nodename(std::string_view name);
  [[nodiscard]] KStatus set_domainname(std::string_view name);

 private:
  UtsNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);

  char nodename_[65]{};
  char domainname_[65]{};
};

class IdMap {
 public:
  struct Extent {
    uint32_t ns_id = 0;
    uint32_t parent_id = 0;
    uint32_t host_id = 0;
    uint32_t count = 0;
  };

  [[nodiscard]] bool empty() const { return extents_.empty(); }
  [[nodiscard]] std::optional<uint32_t> to_host(uint32_t ns_id) const;
  [[nodiscard]] std::optional<uint32_t> to_ns(uint32_t host_id) const;
  [[nodiscard]] KStatus write(std::string_view text, const IdMap* parent,
                              std::optional<uint32_t> only_id);
  [[nodiscard]] size_t format(char* buf, size_t buflen) const;

 private:
  std::vector<Extent> extents_;
};

class UserNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<UserNamespace> create_initial();
  [[nodiscard]] static KRefPtr<UserNamespace> create_child(
      UserNamespace* parent, uint32_t owner_uid);

  [[nodiscard]] const IdMap& uid_map() const { return uid_map_; }
  [[nodiscard]] const IdMap& gid_map() const { return gid_map_; }
  [[nodiscard]] bool setgroups_allowed() const { return setgroups_allowed_; }
  [[nodiscard]] KStatus write_map(bool gid, std::string_view text);
  [[nodiscard]] KStatus write_setgroups(std::string_view text);
  [[nodiscard]] uint32_t map_uid_out(uint32_t host_uid) const;
  [[nodiscard]] uint32_t map_gid_out(uint32_t host_gid) const;
  [[nodiscard]] std::optional<uint32_t> map_uid_in(uint32_t ns_uid) const;
  [[nodiscard]] std::optional<uint32_t> map_gid_in(uint32_t ns_gid) const;

 private:
  UserNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);

  IdMap uid_map_;
  IdMap gid_map_;
  bool setgroups_allowed_ = true;
};

class PidNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<PidNamespace> create_initial();
  [[nodiscard]] static KRefPtr<PidNamespace> create_child(PidNamespace* parent,
                                                         uint32_t owner_uid);

  [[nodiscard]] uint32_t level() const { return level_; }
  [[nodiscard]] uint32_t alloc_pid();

 private:
  PidNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid,
               uint32_t level);

  uint32_t level_ = 0;
  uint32_t next_pid_ = 1;
  bool wrapped_ = false;
};

class IpcNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<IpcNamespace> create_initial();
  [[nodiscard]] static KRefPtr<IpcNamespace> create_child(IpcNamespace* parent,
                                                         uint32_t owner_uid);

 private:
  IpcNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);
};

class NetNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<NetNamespace> create_initial();
  [[nodiscard]] static KRefPtr<NetNamespace> create_child(NetNamespace* parent,
                                                         uint32_t owner_uid);

 private:
  NetNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);
};

class MountNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<MountNamespace> create_initial();
  [[nodiscard]] static KRefPtr<MountNamespace> create_child(
      MountNamespace* parent, uint32_t owner_uid);

 private:
  MountNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);
};

class CgroupNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<CgroupNamespace> create_initial();
  [[nodiscard]] static KRefPtr<CgroupNamespace> create_child(
      CgroupNamespace* parent, Cgroup* root, uint32_t owner_uid);

  [[nodiscard]] Cgroup* root() const { return root_; }

 private:
  CgroupNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid,
                  Cgroup* root);

  Cgroup* root_ = nullptr; /* non-owning; cgroup slots live for the boot */
};

class TimeNamespace : public Namespace {
 public:
  [[nodiscard]] static KRefPtr<TimeNamespace> create_initial();
  [[nodiscard]] static KRefPtr<TimeNamespace> create_child(
      TimeNamespace* parent, uint32_t owner_uid);

  [[nodiscard]] int64_t monotonic_offset_ns() const {
    return monotonic_offset_ns_;
  }
  [[nodiscard]] int64_t boottime_offset_ns() const { return boottime_offset_ns_; }
  [[nodiscard]] KStatus set_offsets(int64_t monotonic_ns, int64_t boottime_ns);
  [[nodiscard]] size_t format(char* buf, size_t buflen) const;

 private:
  TimeNamespace(uint64_t inum, KRefPtr<Namespace> parent, uint32_t owner_uid);

  int64_t monotonic_offset_ns_ = 0;
  int64_t boottime_offset_ns_ = 0;
};

/*
 * Per-process namespace set. The Process owns the proxy; each slot is a
 * KRefPtr so fork can share namespaces and unshare can replace one slot.
 */
class NsProxy {
 public:
  KRefPtr<MountNamespace> mnt;
  KRefPtr<UtsNamespace> uts;
  KRefPtr<IpcNamespace> ipc;
  KRefPtr<PidNamespace> pid;
  KRefPtr<PidNamespace> pid_for_children;
  KRefPtr<NetNamespace> net;
  KRefPtr<UserNamespace> user;
  KRefPtr<CgroupNamespace> cgroup;
  KRefPtr<TimeNamespace> time;
  KRefPtr<TimeNamespace> time_for_children;

  [[nodiscard]] static std::unique_ptr<NsProxy> initial();
  [[nodiscard]] static NsProxy share_from(const NsProxy& src);
  [[nodiscard]] bool attached() const { return static_cast<bool>(mnt); }
  [[nodiscard]] KRefPtr<Namespace> get(NsType type) const;
  [[nodiscard]] KStatus replace(NsType type, KRefPtr<Namespace> ns);
};

class NsDevice;

namespace Ns {

inline constexpr unsigned kCapKill = 5;
inline constexpr unsigned kCapSetgid = 6;
inline constexpr unsigned kCapSetuid = 7;
inline constexpr unsigned kCapSysModule = 16;
inline constexpr unsigned kCapSysChroot = 18;
inline constexpr unsigned kCapSysAdmin = 21;
[[nodiscard]] bool capable(const UserNamespace* target, unsigned cap);
[[nodiscard]] bool administers(const Namespace* target);

void init();

[[nodiscard]] NsProxy* current();
[[nodiscard]] NsProxy* of(const Process* p);
[[nodiscard]] MountNamespace* current_mnt();
[[nodiscard]] UtsNamespace* current_uts();
[[nodiscard]] IpcNamespace* current_ipc();
[[nodiscard]] PidNamespace* current_pid();
[[nodiscard]] NetNamespace* current_net();
[[nodiscard]] UserNamespace* current_user();
[[nodiscard]] CgroupNamespace* current_cgroup();
[[nodiscard]] TimeNamespace* current_time();
[[nodiscard]] NetNamespace* init_net();
[[nodiscard]] UserNamespace* init_user();
[[nodiscard]] bool can_route(const NetNamespace* net, const InetAddr& addr);
[[nodiscard]] MountNamespace* init_mnt();
[[nodiscard]] NetNamespace* rx_net();
[[nodiscard]] NetNamespace* loopback_net();

/* Loopback delivery runs in the sender's net ns; NIC RX stays on init. */
class RxNetGuard {
 public:
  explicit RxNetGuard(NetNamespace* ns);
  ~RxNetGuard();
  RxNetGuard(const RxNetGuard&) = delete;
  RxNetGuard& operator=(const RxNetGuard&) = delete;

 private:
  NetNamespace* prev_ = nullptr;
};

[[nodiscard]] KStatus attach_initial(Process* p);
[[nodiscard]] KStatus clone_into(Process* child, const Process* parent,
                                 uint64_t flags);
void drop(Process* p);

[[nodiscard]] KStatus unshare(uint64_t flags);
[[nodiscard]] KStatus setns(int fd, int nstype);

[[nodiscard]] uint32_t pid_in(const Process* p, const PidNamespace* ns);
[[nodiscard]] uint32_t visible_pid(const Process* p);
[[nodiscard]] uint32_t visible_group(uint32_t host_id);
[[nodiscard]] Process* find_visible(uint32_t ns_pid);
[[nodiscard]] bool visible_in_current_pidns(const Process* p);

[[nodiscard]] uint32_t map_uid_out(const Process* p, uint32_t host_uid);
[[nodiscard]] uint32_t map_gid_out(const Process* p, uint32_t host_gid);

[[nodiscard]] uint64_t apply_monotonic(uint64_t ns);
[[nodiscard]] uint64_t apply_boottime(uint64_t ns);

[[nodiscard]] size_t format_link(const Process* p, NsType type, char* buf,
                                 size_t buflen);
[[nodiscard]] KRefPtr<Namespace> namespace_of(const Process* p, NsType type);
[[nodiscard]] std::optional<NsType> type_from_name(std::string_view name);
[[nodiscard]] const char* name_of(NsType type);
[[nodiscard]] std::span<const NsType> all_types();

[[nodiscard]] Namespace* from_file(File* file);
[[nodiscard]] int64_t ioctl(Namespace* ns, unsigned long req, uintptr_t arg);

}  // namespace Ns
