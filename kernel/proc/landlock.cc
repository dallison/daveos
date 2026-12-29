#include "landlock.h"

#include "file.h"
#include "process.h"
#include "sched.h"
#include "uaccess.h"

#include <new>

namespace Landlock {
namespace {
constexpr uint64_t kAll = (MakeSym << 1) - 1;
constexpr unsigned kMaxLayers = 16;
constexpr unsigned kMaxRules = 128;
static_assert(sizeof(landlock_path_beneath_attr) == 12);

struct Rule {
  KRefPtr<Vnode> node;
  uint64_t allowed = 0;
};
}  // namespace

// All updates run under the kernel lock. Rules are append-only. A domain
// holds the open file and freezes its rule count, so adding a later rule
// can never broaden a domain that has already been installed.
class Ruleset final : public Device {
 public:
  explicit Ruleset(uint64_t mask) : handled(mask), next(head) { head = this; }
  ~Ruleset() override {
    Ruleset** link = &head;
    while (*link != this) link = &(*link)->next;
    *link = next;
  }
  Ruleset* as_ruleset() override { return this; }
  uint32_t mode() const override { return 0600; }

  uint64_t handled;
  unsigned count = 0;
  Rule rules[kMaxRules];
  Ruleset* next;
  static Ruleset* head;
};
Ruleset* Ruleset::head = nullptr;

// File vnodes on disk are reconstructed on lookup. Match the filesystem
// and inode, and retire grants before the allocator can reuse an inode.
void retire(Filesystem* fs, uint64_t inode) {
  for (auto* set = Ruleset::head; set; set = set->next) {
    for (unsigned i = 0; i < set->count; ++i) {
      auto& rule = set->rules[i];
      if (rule.node->fs() == fs && rule.node->fs_id() == inode) rule.allowed = 0;
    }
  }
}

struct Domain {
  KRefPtr<File> file;
  Domain* parent;
  unsigned count;
  unsigned refs = 1;
};

void inherit(Thread& child, const Thread& parent) {
  child.no_new_privs = parent.no_new_privs;
  child.landlock = parent.landlock;
  if (child.landlock) ++child.landlock->refs;
}

void release(Domain* domain) {
  while (domain && --domain->refs == 0) {
    Domain* parent = domain->parent;
    delete domain;
    domain = parent;
  }
}

bool active() {
  return scheduler.current && scheduler.current->landlock;
}

bool allows(const Vnode* node, uint64_t access, const Vnode* parent) {
  if (!active()) return true;
  for (auto* d = scheduler.current->landlock; d; d = d->parent) {
    auto* set = d->file->device()->as_ruleset();
    uint64_t needed = access & set->handled;
    // Union grants on the resolved path within a layer; intersect layers.
    unsigned depth = 0;
    for (auto* p = node; p && needed;) {
      if (++depth > VFS_NAME_MAX) return false;
      for (unsigned i = 0; i < d->count; ++i) {
        const Rule& rule = set->rules[i];
        if (p == rule.node.get() || (p->fs() && p->fs() == rule.node->fs() &&
                                    p->fs_id() == rule.node->fs_id())) {
          needed &= ~rule.allowed;
        }
      }
      // Overlay hard links share a vnode, not necessarily a parent. Don't
      // infer the path used from the first link when the walk isn't known.
      if (p == node && parent) p = parent;
      else if (p->kind() != VnodeKind::Dir && p->nlink() > 1) break;
      else p = p->parent();
    }
    if (needed) return false;
  }
  return true;
}

uint64_t make_access(const Vnode* node) {
  switch (node->kind()) {
    case VnodeKind::Dir: return MakeDir;
    case VnodeKind::Console: return MakeChar;
    case VnodeKind::Block: return MakeBlock;
    case VnodeKind::Sock: return MakeSock;
    case VnodeKind::Fifo: return MakeFifo;
    case VnodeKind::Symlink: return MakeSym;
    default: return MakeReg;
  }
}

int64_t create(uintptr_t attr, size_t size, unsigned flags) {
  if (flags) return flags == LANDLOCK_CREATE_RULESET_VERSION && !attr && !size
                        ? 1 : -DAVEOS_EINVAL;
  if (!attr) return -DAVEOS_EFAULT;
  uint64_t handled;
  if (size < sizeof(handled)) return -DAVEOS_EINVAL;
  if (size > 4096) return -DAVEOS_E2BIG;
  if (!UAccess::copyin(&handled, attr, sizeof(handled))) return -DAVEOS_EFAULT;
  // A newer userspace may supply a larger struct with a zero extension.
  for (size_t off = sizeof(handled); off < size;) {
    uint8_t tail[64];
    size_t n = size - off < sizeof(tail) ? size - off : sizeof(tail);
    if (!UAccess::copyin(tail, attr + off, n)) return -DAVEOS_EFAULT;
    for (size_t i = 0; i < n; ++i) if (tail[i]) return -DAVEOS_E2BIG;
    off += n;
  }
  if (handled & ~kAll) return -DAVEOS_EINVAL;
  if (!handled) return -DAVEOS_ENOMSG;
  std::unique_ptr<Device> set(new (std::nothrow) Ruleset(handled));
  if (!set) return -DAVEOS_ENOMEM;
  auto file = File::adopt_device(std::move(set), VFS_O_RDWR);
  if (!file) return -DAVEOS_ENOMEM;
  return kresult_to_errno(Process::current->fds.share_file(file.get(), true));
}

int64_t add_rule(int fd, int type, uintptr_t attr, unsigned flags) {
  if (flags || type != LANDLOCK_RULE_PATH_BENEATH) return -DAVEOS_EINVAL;
  auto file = Process::current->fds.file_ref(fd);
  if (!file) return -DAVEOS_EBADF;
  auto* set = file->device() ? file->device()->as_ruleset() : nullptr;
  if (!set) return -DAVEOS_EBADFD;
  landlock_path_beneath_attr path{};
  if (!UAccess::copyin(&path, attr, sizeof(path))) return -DAVEOS_EFAULT;
  if (!path.allowed_access) return -DAVEOS_ENOMSG;
  if (path.allowed_access & ~set->handled) return -DAVEOS_EINVAL;
  auto parent = Process::current->fds.file_ref(path.parent_fd);
  if (!parent) return -DAVEOS_EBADF;
  auto* node = parent->path_node();
  if (!node) return -DAVEOS_EBADFD;
  if (node->kind() != VnodeKind::Dir &&
      (path.allowed_access & ~(ReadFile | WriteFile | Execute))) return -DAVEOS_EINVAL;
  if (set->count == kMaxRules) return -DAVEOS_E2BIG;
  Rule& rule = set->rules[set->count];
  rule.node = KRefPtr<Vnode>::share(node);
  rule.allowed = path.allowed_access;
  ++set->count;
  return 0;
}

int64_t restrict_self(int fd, unsigned flags) {
  Thread* t = scheduler.current;
  constexpr uint64_t kSysAdmin = 1ull << 21;
  if (!t->no_new_privs && !(Process::current->cap_eff_ & kSysAdmin))
    return -DAVEOS_EPERM;
  if (flags) return -DAVEOS_EINVAL;
  auto file = Process::current->fds.file_ref(fd);
  if (!file) return -DAVEOS_EBADF;
  auto* set = file->device() ? file->device()->as_ruleset() : nullptr;
  if (!set) return -DAVEOS_EBADFD;
  unsigned layers = 0;
  for (auto* d = t->landlock; d; d = d->parent)
    if (++layers == kMaxLayers) return -DAVEOS_E2BIG;
  // Transfer the thread's reference to its previous layer to the new one.
  auto* domain = new (std::nothrow) Domain{std::move(file), t->landlock, set->count};
  if (!domain) return -DAVEOS_ENOMEM;
  t->landlock = domain;
  return 0;
}
}  // namespace Landlock
