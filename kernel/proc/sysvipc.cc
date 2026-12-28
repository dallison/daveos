#include "sysvipc.h"

#include "daveos_syscalls.h"
#include "mutex.h"
#include "pmm.h"
#include "ns.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr int kIpcPrivate = 0;
constexpr int kIpcCreat = 01000;
constexpr int kIpcExcl = 02000;
constexpr int kIpcNowait = 04000;
constexpr int kIpcRmid = 0;
constexpr int kIpcSet = 1;
constexpr int kIpcStat = 2;
constexpr int kMsgNoerror = 010000;
constexpr int kShmRdonly = 010000;
constexpr int kShmRnd = 020000;
constexpr int kShmRemap = 040000;
constexpr int kShmExec = 0100000;
constexpr int kShmlba = 4096;
constexpr int kGetpid = 11;
constexpr int kGetval = 12;
constexpr int kGetall = 13;
constexpr int kGetncnt = 14;
constexpr int kGetzcnt = 15;
constexpr int kSetval = 16;
constexpr int kSetall = 17;
constexpr int kWaiters = 8;
constexpr int kAttachCap = 128;

struct IpcPerm {
  int32_t key;
  uint32_t uid;
  uint32_t gid;
  uint32_t cuid;
  uint32_t cgid;
  uint32_t mode;
  uint16_t seq;
  uint16_t pad1;
  uint64_t unused1;
  uint64_t unused2;
};
static_assert(sizeof(IpcPerm) == 48);

struct ShmidDs {
  IpcPerm shm_perm;
  uint64_t shm_segsz;
  int64_t shm_atime;
  int64_t shm_dtime;
  int64_t shm_ctime;
  int32_t shm_cpid;
  int32_t shm_lpid;
  uint64_t shm_nattch;
  uint64_t unused4;
  uint64_t unused5;
};
static_assert(sizeof(ShmidDs) == 112);

struct MsqidDs {
  IpcPerm msg_perm;
  int64_t msg_stime;
  int64_t msg_rtime;
  int64_t msg_ctime;
  uint64_t msg_cbytes;
  uint64_t msg_qnum;
  uint64_t msg_qbytes;
  int32_t msg_lspid;
  int32_t msg_lrpid;
  uint64_t unused[2];
};
static_assert(sizeof(MsqidDs) == 120);

struct SemidDs {
  IpcPerm sem_perm;
  int64_t sem_otime;
  int64_t sem_ctime;
  uint64_t sem_nsems;
  uint64_t unused[2];
};
static_assert(sizeof(SemidDs) == 88);

struct Sembuf {
  uint16_t sem_num;
  int16_t sem_op;
  int16_t sem_flg;
};

struct ShmSeg {
  int id;
  int key;
  size_t size;
  IpcPerm perm;
  Vnode* vn;
  int nattch;
  bool used;
  bool removed;
  int32_t cpid;
  int32_t lpid;
  int64_t atime;
  int64_t dtime;
  int64_t ctime;
  IpcNamespace* ns;
};

struct Attach {
  Process* proc;
  int shmid;
  uintptr_t addr;
  size_t size;
};

struct Msg {
  int64_t type;
  size_t size;
  uint8_t* data;
  Msg* next;
};

struct MsgQ {
  int id;
  int key;
  IpcPerm perm;
  Msg* head;
  Msg* tail;
  uint64_t qnum;
  uint64_t cbytes;
  uint64_t qbytes;
  int32_t lspid;
  int32_t lrpid;
  int64_t stime;
  int64_t rtime;
  int64_t ctime;
  bool used;
  bool removed;
  Thread* send_wait[kWaiters];
  Thread* recv_wait[kWaiters];
  IpcNamespace* ns;
};

struct SemSet {
  int id;
  int key;
  IpcPerm perm;
  int nsems;
  uint16_t* val;
  int32_t* pid;
  uint16_t* ncnt;
  uint16_t* zcnt;
  int64_t otime;
  int64_t ctime;
  bool used;
  bool removed;
  Thread* wait[kWaiters];
  IpcNamespace* ns;
};

Mutex g_lock;
ShmSeg g_shm[kSysvShmmni];
Attach g_attach[kAttachCap];
MsgQ g_msg[kSysvMsgmni];
SemSet g_sem[kSysvSemmni];
int g_shm_next = 1;
int g_msg_next = 1;
int g_sem_next = 1;
uint16_t g_seq = 1;

int64_t now_sec() {
  return static_cast<int64_t>(timer.realtime_ns() / 1000000000ull);
}

void fill_perm(IpcPerm* perm, int key, int flags) {
  memset(perm, 0, sizeof(*perm));
  perm->key = key;
  Process* p = Process::current;
  perm->uid = p != nullptr ? p->euid() : 0;
  perm->gid = p != nullptr ? p->egid() : 0;
  perm->cuid = perm->uid;
  perm->cgid = perm->gid;
  perm->mode = static_cast<uint32_t>(flags & 0777);
  perm->seq = g_seq++;
}

bool ipc_ok(const IpcPerm& perm, bool write) {
  Process* p = Process::current;
  if (p == nullptr) {
    return false;
  }
  if (p->euid() == 0) {
    return true;
  }
  uint32_t bits = perm.mode & 0007u;
  if (p->euid() == perm.uid || p->euid() == perm.cuid) {
    bits = (perm.mode >> 6) & 0007u;
  } else if (p->egid() == perm.gid || p->egid() == perm.cgid) {
    bits = (perm.mode >> 3) & 0007u;
  }
  uint32_t need = write ? 2u : 4u;
  return (bits & need) == need;
}

bool ipc_owner(const IpcPerm& perm) {
  Process* p = Process::current;
  if (p == nullptr) {
    return false;
  }
  return p->euid() == 0 || p->euid() == perm.uid || p->euid() == perm.cuid;
}

void add_waiter(Thread** slots, Thread* t) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == t) {
      return;
    }
  }
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == nullptr) {
      slots[i] = t;
      return;
    }
  }
}

void clear_waiter(Thread** slots, Thread* t) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == t) {
      slots[i] = nullptr;
    }
  }
}

void wake_all(Thread** slots) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == nullptr) {
      continue;
    }
    Thread* t = slots[i];
    slots[i] = nullptr;
    thread_complete_io(*t, 0);
    scheduler.wake(*t);
  }
}

bool cancel_wait(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* slots = static_cast<Thread**>(ctx);
  MutexGuard g(g_lock);
  clear_waiter(slots, t);
  return true;
}

int64_t park(Thread** slots) {
  Thread* self = scheduler.current;
  if (self == nullptr) {
    return -DAVEOS_EINVAL;
  }
  add_waiter(slots, self);
  thread_arm_io_cancel(*self, &cancel_wait, slots, 0, false);
  self->state = THREAD_WAITING;
  g_lock.unlock();
  int64_t waited = thread_wait_io();
  g_lock.lock();
  clear_waiter(slots, self);
  return waited;
}

bool ipc_visible(IpcNamespace* ns) {
  IpcNamespace* cur = Ns::current_ipc();
  return ns == nullptr || cur == nullptr || ns == cur;
}

ShmSeg* shm_by_id(int id) {
  for (int i = 0; i < kSysvShmmni; i++) {
    if (g_shm[i].used && g_shm[i].id == id && ipc_visible(g_shm[i].ns)) {
      return &g_shm[i];
    }
  }
  return nullptr;
}

ShmSeg* shm_by_key(int key) {
  if (key == kIpcPrivate) {
    return nullptr;
  }
  for (int i = 0; i < kSysvShmmni; i++) {
    if (g_shm[i].used && !g_shm[i].removed && g_shm[i].key == key &&
        ipc_visible(g_shm[i].ns)) {
      return &g_shm[i];
    }
  }
  return nullptr;
}

ShmSeg* shm_slot() {
  for (int i = 0; i < kSysvShmmni; i++) {
    if (!g_shm[i].used) {
      return &g_shm[i];
    }
  }
  return nullptr;
}

void shm_destroy(ShmSeg* seg) {
  if (seg == nullptr) {
    return;
  }
  if (seg->vn != nullptr) {
    seg->vn->put();
    seg->vn = nullptr;
  }
  *seg = ShmSeg{};
}

Attach* attach_slot() {
  for (int i = 0; i < kAttachCap; i++) {
    if (g_attach[i].proc == nullptr) {
      return &g_attach[i];
    }
  }
  return nullptr;
}

void drop_attach(Attach* a) {
  if (a == nullptr || a->proc == nullptr) {
    return;
  }
  ShmSeg* seg = nullptr;
  for (int i = 0; i < kSysvShmmni; i++) {
    if (g_shm[i].used && g_shm[i].id == a->shmid) {
      seg = &g_shm[i];
      break;
    }
  }
  a->proc = nullptr;
  a->shmid = 0;
  a->addr = 0;
  a->size = 0;
  if (seg == nullptr) {
    return;
  }
  if (seg->nattch > 0) {
    seg->nattch--;
  }
  seg->dtime = now_sec();
  Process* p = Process::current;
  seg->lpid = p != nullptr ? static_cast<int32_t>(p->id) : 0;
  if (seg->removed && seg->nattch == 0) {
    shm_destroy(seg);
  }
}

MsgQ* msg_by_id(int id) {
  for (int i = 0; i < kSysvMsgmni; i++) {
    if (g_msg[i].used && g_msg[i].id == id && ipc_visible(g_msg[i].ns)) {
      return &g_msg[i];
    }
  }
  return nullptr;
}

MsgQ* msg_by_key(int key) {
  if (key == kIpcPrivate) {
    return nullptr;
  }
  for (int i = 0; i < kSysvMsgmni; i++) {
    if (g_msg[i].used && !g_msg[i].removed && g_msg[i].key == key &&
        ipc_visible(g_msg[i].ns)) {
      return &g_msg[i];
    }
  }
  return nullptr;
}

void msg_free_list(MsgQ* q) {
  Msg* m = q->head;
  while (m != nullptr) {
    Msg* next = m->next;
    delete[] m->data;
    delete m;
    m = next;
  }
  q->head = nullptr;
  q->tail = nullptr;
  q->qnum = 0;
  q->cbytes = 0;
}

bool msg_waiters(const MsgQ* q) {
  for (int i = 0; i < kWaiters; i++) {
    if (q->send_wait[i] != nullptr || q->recv_wait[i] != nullptr) {
      return true;
    }
  }
  return false;
}

void msg_maybe_free(MsgQ* q) {
  if (q != nullptr && q->removed && !msg_waiters(q)) {
    msg_free_list(q);
    *q = MsgQ{};
  }
}

SemSet* sem_by_id(int id) {
  for (int i = 0; i < kSysvSemmni; i++) {
    if (g_sem[i].used && g_sem[i].id == id && ipc_visible(g_sem[i].ns)) {
      return &g_sem[i];
    }
  }
  return nullptr;
}

SemSet* sem_by_key(int key) {
  if (key == kIpcPrivate) {
    return nullptr;
  }
  for (int i = 0; i < kSysvSemmni; i++) {
    if (g_sem[i].used && !g_sem[i].removed && g_sem[i].key == key &&
        ipc_visible(g_sem[i].ns)) {
      return &g_sem[i];
    }
  }
  return nullptr;
}

void sem_free(SemSet* s) {
  delete[] s->val;
  delete[] s->pid;
  delete[] s->ncnt;
  delete[] s->zcnt;
  *s = SemSet{};
}

bool sem_waiters(const SemSet* s) {
  for (int i = 0; i < kWaiters; i++) {
    if (s->wait[i] != nullptr) {
      return true;
    }
  }
  return false;
}

void sem_maybe_free(SemSet* s) {
  if (s != nullptr && s->removed && !sem_waiters(s)) {
    sem_free(s);
  }
}

bool msg_match(int64_t type, int64_t want) {
  if (want == 0) {
    return true;
  }
  if (want > 0) {
    return type == want;
  }
  return type <= -want;
}

Msg* msg_find(MsgQ* q, int64_t want, Msg*** link_out) {
  Msg** link = &q->head;
  while (*link != nullptr) {
    if (msg_match((*link)->type, want)) {
      if (link_out != nullptr) {
        *link_out = link;
      }
      return *link;
    }
    link = &(*link)->next;
  }
  return nullptr;
}

bool sem_can_apply(SemSet* s, const Sembuf* ops, size_t nsops) {
  uint16_t tmp[kSysvSemmsl];
  memcpy(tmp, s->val, static_cast<size_t>(s->nsems) * sizeof(uint16_t));
  for (size_t i = 0; i < nsops; i++) {
    int n = ops[i].sem_num;
    int v = static_cast<int>(tmp[n]) + ops[i].sem_op;
    if (ops[i].sem_op == 0) {
      if (tmp[n] != 0) {
        return false;
      }
    } else if (v < 0) {
      return false;
    } else if (v > kSysvSemvmx) {
      return false;
    } else {
      tmp[n] = static_cast<uint16_t>(v);
    }
  }
  return true;
}

void sem_apply(SemSet* s, const Sembuf* ops, size_t nsops) {
  Process* p = Process::current;
  int32_t pid = p != nullptr ? static_cast<int32_t>(p->id) : 0;
  for (size_t i = 0; i < nsops; i++) {
    int n = ops[i].sem_num;
    int v = static_cast<int>(s->val[n]) + ops[i].sem_op;
    s->val[n] = static_cast<uint16_t>(v);
    s->pid[n] = pid;
  }
  s->otime = now_sec();
}

int parse_timeout_us(uintptr_t uaddr, int64_t* remaining_us) {
  if (uaddr == 0) {
    *remaining_us = -1;
    return 0;
  }
  uint8_t ts[16]{};
  if (!UAccess::copyin(ts, uaddr, sizeof(ts))) {
    return -DAVEOS_EFAULT;
  }
  int64_t sec = 0;
  int64_t nsec = 0;
  memcpy(&sec, ts, sizeof(sec));
  memcpy(&nsec, ts + sizeof(sec), sizeof(nsec));
  if (nsec < 0 || nsec >= 1000000000) {
    return -DAVEOS_EINVAL;
  }
  if (sec < 0) {
    *remaining_us = 0;
    return 0;
  }
  const uint64_t now = timer.realtime_ns();
  const uint64_t deadline =
      static_cast<uint64_t>(sec) * 1000000000ull + static_cast<uint64_t>(nsec);
  if (deadline <= now) {
    *remaining_us = 0;
    return 0;
  }
  uint64_t us = (deadline - now) / 1000ull;
  if (us > 0x7fffffffffffffffull) {
    us = 0x7fffffffffffffffull;
  }
  *remaining_us = static_cast<int64_t>(us);
  return 0;
}

size_t append(char* buf, size_t buflen, size_t used, const char* text) {
  if (buf == nullptr || text == nullptr || used >= buflen) {
    return used;
  }
  size_t n = strlen(text);
  if (used + n >= buflen) {
    n = buflen - used - 1;
  }
  memcpy(buf + used, text, n);
  used += n;
  buf[used] = '\0';
  return used;
}

}  // namespace

int64_t sysv_shmget(int key, uint64_t size, int shmflg) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  if (ShmSeg* have = shm_by_key(key); have != nullptr) {
    if ((shmflg & kIpcCreat) != 0 && (shmflg & kIpcExcl) != 0) {
      return -DAVEOS_EEXIST;
    }
    if (size > have->size) {
      return -DAVEOS_EINVAL;
    }
    if (!ipc_ok(have->perm, (shmflg & 0222) != 0)) {
      return -DAVEOS_EACCES;
    }
    return have->id;
  }
  if ((shmflg & kIpcCreat) == 0 && key != kIpcPrivate) {
    return -DAVEOS_ENOENT;
  }
  if (size == 0 || size > kSysvShmmax) {
    return -DAVEOS_EINVAL;
  }
  ShmSeg* slot = shm_slot();
  if (slot == nullptr) {
    return -DAVEOS_ENOSPC;
  }
  size_t map_len = static_cast<size_t>((size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u));
  auto vn = Vnode::create(VnodeKind::Reg, "sysvshm", nullptr, 0);
  if (!vn) {
    return -DAVEOS_ENOMEM;
  }
  vn->init_memfd(0);
  if (auto st = vn->ensure_shm_pages(map_len); !st) {
    return -DAVEOS_ENOMEM;
  }
  *slot = ShmSeg{};
  slot->used = true;
  slot->id = g_shm_next++;
  slot->key = key;
  slot->size = map_len;
  slot->vn = vn.release();
  fill_perm(&slot->perm, key, shmflg);
  slot->cpid = static_cast<int32_t>(Process::current->id);
  slot->ctime = now_sec();
  slot->ns = Ns::current_ipc();
  return slot->id;
}

int64_t sysv_shmat(int shmid, uintptr_t shmaddr, int shmflg) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  Vnode* vn = nullptr;
  size_t size = 0;
  {
    MutexGuard g(g_lock);
    ShmSeg* seg = shm_by_id(shmid);
    if (seg == nullptr) {
      return -DAVEOS_EINVAL;
    }
    bool write = (shmflg & kShmRdonly) == 0;
    if (!ipc_ok(seg->perm, write)) {
      return -DAVEOS_EACCES;
    }
    vn = seg->vn;
    size = seg->size;
    if (vn != nullptr) {
      vn->ref();
    }
  }
  if (vn == nullptr) {
    return -DAVEOS_EINVAL;
  }
  int prot = DAVEOS_PROT_READ;
  if ((shmflg & kShmRdonly) == 0) {
    prot |= DAVEOS_PROT_WRITE;
  }
  if ((shmflg & kShmExec) != 0) {
    prot |= DAVEOS_PROT_EXEC;
  }
  uintptr_t want = shmaddr;
  bool fixed = false;
  bool remap = (shmflg & kShmRemap) != 0;
  if (want != 0) {
    if ((shmflg & kShmRnd) != 0) {
      want &= ~static_cast<uintptr_t>(kShmlba - 1);
    }
    if ((want & (PAGE_SIZE - 1u)) != 0) {
      return -DAVEOS_EINVAL;
    }
    fixed = true;
  } else if (remap) {
    return -DAVEOS_EINVAL;
  }
  auto mapped = Process::current->map_shm_vnode(vn, want, size, prot, fixed,
                                                remap);
  vn->put();
  if (!mapped) {
    if (mapped.error() == KError::Nomem) {
      return -DAVEOS_ENOMEM;
    }
    if (mapped.error() == KError::Exist) {
      return -DAVEOS_EINVAL;
    }
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  ShmSeg* seg = shm_by_id(shmid);
  if (seg == nullptr) {
    (void)Process::current->munmap(*mapped, size);
    return -DAVEOS_EINVAL;
  }
  Attach* slot = attach_slot();
  if (slot == nullptr) {
    (void)Process::current->munmap(*mapped, size);
    return -DAVEOS_ENOMEM;
  }
  slot->proc = Process::current;
  slot->shmid = shmid;
  slot->addr = *mapped;
  slot->size = size;
  seg->nattch++;
  seg->lpid = static_cast<int32_t>(Process::current->id);
  seg->atime = now_sec();
  return static_cast<int64_t>(*mapped);
}

int64_t sysv_shmdt(uintptr_t shmaddr) {
  if (Process::current == nullptr || shmaddr == 0) {
    return -DAVEOS_EINVAL;
  }
  size_t size = 0;
  {
    MutexGuard g(g_lock);
    Attach* found = nullptr;
    for (int i = 0; i < kAttachCap; i++) {
      if (g_attach[i].proc == Process::current && g_attach[i].addr == shmaddr) {
        found = &g_attach[i];
        break;
      }
    }
    if (found == nullptr) {
      return -DAVEOS_EINVAL;
    }
    size = found->size;
  }
  if (auto st = Process::current->munmap(shmaddr, size); !st) {
    return -DAVEOS_EINVAL;
  }
  return 0;
}

int64_t sysv_shmctl(int shmid, int cmd, uintptr_t buf) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  ShmSeg* seg = shm_by_id(shmid);
  if (seg == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (cmd == kIpcStat) {
    if (buf == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_ok(seg->perm, false)) {
      return -DAVEOS_EACCES;
    }
    ShmidDs ds{};
    ds.shm_perm = seg->perm;
    ds.shm_segsz = seg->size;
    ds.shm_atime = seg->atime;
    ds.shm_dtime = seg->dtime;
    ds.shm_ctime = seg->ctime;
    ds.shm_cpid = seg->cpid;
    ds.shm_lpid = seg->lpid;
    ds.shm_nattch = static_cast<uint64_t>(seg->nattch);
    if (!UAccess::copyout(buf, &ds, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (cmd == kIpcSet) {
    if (buf == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_owner(seg->perm)) {
      return -DAVEOS_EPERM;
    }
    ShmidDs ds{};
    if (!UAccess::copyin(&ds, buf, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    seg->perm.uid = ds.shm_perm.uid;
    seg->perm.gid = ds.shm_perm.gid;
    seg->perm.mode = (seg->perm.mode & ~0777u) | (ds.shm_perm.mode & 0777u);
    seg->ctime = now_sec();
    return 0;
  }
  if (cmd == kIpcRmid) {
    if (!ipc_owner(seg->perm)) {
      return -DAVEOS_EPERM;
    }
    seg->removed = true;
    seg->key = kIpcPrivate;
    seg->perm.key = kIpcPrivate;
    seg->ctime = now_sec();
    if (seg->nattch == 0) {
      shm_destroy(seg);
    }
    return 0;
  }
  return -DAVEOS_EINVAL;
}

int64_t sysv_msgget(int key, int msgflg) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  if (MsgQ* have = msg_by_key(key); have != nullptr) {
    if ((msgflg & kIpcCreat) != 0 && (msgflg & kIpcExcl) != 0) {
      return -DAVEOS_EEXIST;
    }
    if (!ipc_ok(have->perm, (msgflg & 0222) != 0)) {
      return -DAVEOS_EACCES;
    }
    return have->id;
  }
  if ((msgflg & kIpcCreat) == 0 && key != kIpcPrivate) {
    return -DAVEOS_ENOENT;
  }
  MsgQ* slot = nullptr;
  for (int i = 0; i < kSysvMsgmni; i++) {
    if (!g_msg[i].used) {
      slot = &g_msg[i];
      break;
    }
  }
  if (slot == nullptr) {
    return -DAVEOS_ENOSPC;
  }
  *slot = MsgQ{};
  slot->used = true;
  slot->id = g_msg_next++;
  slot->key = key;
  fill_perm(&slot->perm, key, msgflg);
  slot->qbytes = kSysvMsgmnb;
  slot->ctime = now_sec();
  slot->ns = Ns::current_ipc();
  return slot->id;
}

int64_t sysv_msgsnd(int msqid, uintptr_t msgp, uint64_t msgsz, int msgflg) {
  if (Process::current == nullptr || msgp == 0) {
    return msgp == 0 ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
  }
  if (msgsz > kSysvMsgmax) {
    return -DAVEOS_EINVAL;
  }
  int64_t type = 0;
  if (!UAccess::copyin(&type, msgp, sizeof(type))) {
    return -DAVEOS_EFAULT;
  }
  if (type < 1) {
    return -DAVEOS_EINVAL;
  }
  uint8_t* data = nullptr;
  if (msgsz > 0) {
    data = new (std::nothrow) uint8_t[msgsz];
    if (data == nullptr) {
      return -DAVEOS_ENOMEM;
    }
    if (!UAccess::copyin(data, msgp + sizeof(type), static_cast<size_t>(msgsz))) {
      delete[] data;
      return -DAVEOS_EFAULT;
    }
  }
  g_lock.lock();
  for (;;) {
    MsgQ* q = msg_by_id(msqid);
    if (q == nullptr) {
      g_lock.unlock();
      delete[] data;
      return -DAVEOS_EINVAL;
    }
    if (q->removed) {
      g_lock.unlock();
      delete[] data;
      return -DAVEOS_EIDRM;
    }
    if (!ipc_ok(q->perm, true)) {
      g_lock.unlock();
      delete[] data;
      return -DAVEOS_EACCES;
    }
    if (q->cbytes + msgsz <= q->qbytes) {
      Msg* m = new (std::nothrow) Msg{};
      if (m == nullptr) {
        g_lock.unlock();
        delete[] data;
        return -DAVEOS_ENOMEM;
      }
      m->type = type;
      m->size = static_cast<size_t>(msgsz);
      m->data = data;
      m->next = nullptr;
      if (q->tail != nullptr) {
        q->tail->next = m;
      } else {
        q->head = m;
      }
      q->tail = m;
      q->qnum++;
      q->cbytes += msgsz;
      q->lspid = static_cast<int32_t>(Process::current->id);
      q->stime = now_sec();
      wake_all(q->recv_wait);
      g_lock.unlock();
      return 0;
    }
    if ((msgflg & kIpcNowait) != 0) {
      g_lock.unlock();
      delete[] data;
      return -DAVEOS_EAGAIN;
    }
    int64_t waited = park(q->send_wait);
    if (waited < 0) {
      g_lock.unlock();
      delete[] data;
      return waited;
    }
  }
}

int64_t sysv_msgrcv(int msqid, uintptr_t msgp, uint64_t msgsz, int64_t msgtyp,
                    int msgflg) {
  if (Process::current == nullptr || msgp == 0) {
    return msgp == 0 ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
  }
  g_lock.lock();
  for (;;) {
    MsgQ* q = msg_by_id(msqid);
    if (q == nullptr) {
      g_lock.unlock();
      return -DAVEOS_EINVAL;
    }
    if (q->removed) {
      g_lock.unlock();
      return -DAVEOS_EIDRM;
    }
    if (!ipc_ok(q->perm, false)) {
      g_lock.unlock();
      return -DAVEOS_EACCES;
    }
    Msg** link = nullptr;
    Msg* m = msg_find(q, msgtyp, &link);
    if (m != nullptr) {
      if (m->size > msgsz && (msgflg & kMsgNoerror) == 0) {
        g_lock.unlock();
        return -DAVEOS_E2BIG;
      }
      size_t n = m->size < msgsz ? m->size : static_cast<size_t>(msgsz);
      int64_t type = m->type;
      g_lock.unlock();
      if (!UAccess::copyout(msgp, &type, sizeof(type))) {
        return -DAVEOS_EFAULT;
      }
      if (n > 0 && !UAccess::copyout(msgp + sizeof(type), m->data, n)) {
        return -DAVEOS_EFAULT;
      }
      g_lock.lock();
      q = msg_by_id(msqid);
      if (q == nullptr || q->removed) {
        g_lock.unlock();
        return -DAVEOS_EIDRM;
      }
      link = nullptr;
      Msg* again = msg_find(q, msgtyp, &link);
      if (again != m) {
        /* Another receiver took it; retry. */
        continue;
      }
      *link = m->next;
      if (q->tail == m) {
        q->tail = q->head;
        if (q->tail != nullptr) {
          while (q->tail->next != nullptr) {
            q->tail = q->tail->next;
          }
        }
      }
      q->qnum--;
      q->cbytes -= m->size;
      q->lrpid = static_cast<int32_t>(Process::current->id);
      q->rtime = now_sec();
      delete[] m->data;
      delete m;
      wake_all(q->send_wait);
      g_lock.unlock();
      return static_cast<int64_t>(n);
    }
    if ((msgflg & kIpcNowait) != 0) {
      g_lock.unlock();
      return -DAVEOS_ENOMSG;
    }
    int64_t waited = park(q->recv_wait);
    if (waited < 0) {
      g_lock.unlock();
      return waited;
    }
  }
}

int64_t sysv_msgctl(int msqid, int cmd, uintptr_t buf) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  MsgQ* q = msg_by_id(msqid);
  if (q == nullptr || q->removed) {
    return -DAVEOS_EINVAL;
  }
  if (cmd == kIpcStat) {
    if (buf == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_ok(q->perm, false)) {
      return -DAVEOS_EACCES;
    }
    MsqidDs ds{};
    ds.msg_perm = q->perm;
    ds.msg_stime = q->stime;
    ds.msg_rtime = q->rtime;
    ds.msg_ctime = q->ctime;
    ds.msg_cbytes = q->cbytes;
    ds.msg_qnum = q->qnum;
    ds.msg_qbytes = q->qbytes;
    ds.msg_lspid = q->lspid;
    ds.msg_lrpid = q->lrpid;
    if (!UAccess::copyout(buf, &ds, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (cmd == kIpcSet) {
    if (buf == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_owner(q->perm)) {
      return -DAVEOS_EPERM;
    }
    MsqidDs ds{};
    if (!UAccess::copyin(&ds, buf, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    q->perm.uid = ds.msg_perm.uid;
    q->perm.gid = ds.msg_perm.gid;
    q->perm.mode = (q->perm.mode & ~0777u) | (ds.msg_perm.mode & 0777u);
    if (ds.msg_qbytes > 0) {
      q->qbytes = ds.msg_qbytes;
    }
    q->ctime = now_sec();
    return 0;
  }
  if (cmd == kIpcRmid) {
    if (!ipc_owner(q->perm)) {
      return -DAVEOS_EPERM;
    }
    q->removed = true;
    q->key = kIpcPrivate;
    wake_all(q->send_wait);
    wake_all(q->recv_wait);
    msg_maybe_free(q);
    return 0;
  }
  return -DAVEOS_EINVAL;
}

int64_t sysv_semget(int key, int nsems, int semflg) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  if (SemSet* have = sem_by_key(key); have != nullptr) {
    if ((semflg & kIpcCreat) != 0 && (semflg & kIpcExcl) != 0) {
      return -DAVEOS_EEXIST;
    }
    if (nsems > 0 && nsems > have->nsems) {
      return -DAVEOS_EINVAL;
    }
    if (!ipc_ok(have->perm, (semflg & 0222) != 0)) {
      return -DAVEOS_EACCES;
    }
    return have->id;
  }
  if ((semflg & kIpcCreat) == 0 && key != kIpcPrivate) {
    return -DAVEOS_ENOENT;
  }
  if (nsems <= 0 || nsems > kSysvSemmsl) {
    return -DAVEOS_EINVAL;
  }
  SemSet* slot = nullptr;
  for (int i = 0; i < kSysvSemmni; i++) {
    if (!g_sem[i].used) {
      slot = &g_sem[i];
      break;
    }
  }
  if (slot == nullptr) {
    return -DAVEOS_ENOSPC;
  }
  auto* val = new (std::nothrow) uint16_t[nsems];
  auto* pid = new (std::nothrow) int32_t[nsems];
  auto* ncnt = new (std::nothrow) uint16_t[nsems];
  auto* zcnt = new (std::nothrow) uint16_t[nsems];
  if (val == nullptr || pid == nullptr || ncnt == nullptr || zcnt == nullptr) {
    delete[] val;
    delete[] pid;
    delete[] ncnt;
    delete[] zcnt;
    return -DAVEOS_ENOMEM;
  }
  memset(val, 0, static_cast<size_t>(nsems) * sizeof(uint16_t));
  memset(pid, 0, static_cast<size_t>(nsems) * sizeof(int32_t));
  memset(ncnt, 0, static_cast<size_t>(nsems) * sizeof(uint16_t));
  memset(zcnt, 0, static_cast<size_t>(nsems) * sizeof(uint16_t));
  *slot = SemSet{};
  slot->used = true;
  slot->id = g_sem_next++;
  slot->key = key;
  fill_perm(&slot->perm, key, semflg);
  slot->nsems = nsems;
  slot->val = val;
  slot->pid = pid;
  slot->ncnt = ncnt;
  slot->zcnt = zcnt;
  slot->ctime = now_sec();
  slot->ns = Ns::current_ipc();
  return slot->id;
}

int64_t sysv_semtimedop(int semid, uintptr_t sops, uint64_t nsops,
                        uintptr_t timeout) {
  if (Process::current == nullptr || sops == 0) {
    return sops == 0 ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
  }
  if (nsops == 0 || nsops > static_cast<uint64_t>(kSysvSemopm)) {
    return -DAVEOS_E2BIG;
  }
  Sembuf ops[kSysvSemopm];
  size_t bytes = static_cast<size_t>(nsops) * 6u;
  uint8_t raw[kSysvSemopm * 6];
  if (!UAccess::copyin(raw, sops, bytes)) {
    return -DAVEOS_EFAULT;
  }
  for (uint64_t i = 0; i < nsops; i++) {
    memcpy(&ops[i].sem_num, raw + i * 6, 2);
    memcpy(&ops[i].sem_op, raw + i * 6 + 2, 2);
    memcpy(&ops[i].sem_flg, raw + i * 6 + 4, 2);
  }
  int64_t remaining_us = -1;
  if (int err = parse_timeout_us(timeout, &remaining_us); err != 0) {
    return err;
  }
  bool nowait = false;
  g_lock.lock();
  for (;;) {
    SemSet* s = sem_by_id(semid);
    if (s == nullptr) {
      g_lock.unlock();
      return -DAVEOS_EINVAL;
    }
    if (s->removed) {
      g_lock.unlock();
      return -DAVEOS_EIDRM;
    }
    bool write = false;
    for (uint64_t i = 0; i < nsops; i++) {
      if (ops[i].sem_num >= static_cast<uint16_t>(s->nsems)) {
        g_lock.unlock();
        return -DAVEOS_EFBIG;
      }
      if (ops[i].sem_op != 0) {
        write = true;
      }
      if ((ops[i].sem_flg & kIpcNowait) != 0) {
        nowait = true;
      }
    }
    if (!ipc_ok(s->perm, write)) {
      g_lock.unlock();
      return -DAVEOS_EACCES;
    }
    if (sem_can_apply(s, ops, static_cast<size_t>(nsops))) {
      sem_apply(s, ops, static_cast<size_t>(nsops));
      wake_all(s->wait);
      g_lock.unlock();
      return 0;
    }
    for (uint64_t i = 0; i < nsops; i++) {
      int v = static_cast<int>(s->val[ops[i].sem_num]) + ops[i].sem_op;
      if (ops[i].sem_op != 0 && v > kSysvSemvmx) {
        g_lock.unlock();
        return -DAVEOS_ERANGE;
      }
    }
    if (nowait || remaining_us == 0) {
      g_lock.unlock();
      return remaining_us == 0 ? -DAVEOS_EAGAIN : -DAVEOS_EAGAIN;
    }
    if (remaining_us > 0) {
      Thread* self = scheduler.current;
      add_waiter(s->wait, self);
      thread_arm_io_cancel(*self, &cancel_wait, s->wait, 0, false);
      self->io_timed = 1;
      self->io_timeout_result = -static_cast<int64_t>(DAVEOS_EAGAIN);
      uint32_t ticks = 1;
      if (remaining_us > 10000) {
        uint64_t t = (static_cast<uint64_t>(remaining_us) + 9999ull) / 10000ull;
        if (t > 0xffffffffull) {
          t = 0xffffffffull;
        }
        ticks = static_cast<uint32_t>(t);
      }
      g_lock.unlock();
      scheduler.sleep_current(ticks);
      int64_t waited = thread_wait_io();
      g_lock.lock();
      clear_waiter(s->wait, self);
      if (waited == -static_cast<int64_t>(DAVEOS_EAGAIN)) {
        g_lock.unlock();
        return -DAVEOS_EAGAIN;
      }
      if (waited < 0) {
        g_lock.unlock();
        return waited;
      }
      remaining_us = 0;
      continue;
    }
    int64_t waited = park(s->wait);
    if (waited < 0) {
      g_lock.unlock();
      return waited;
    }
  }
}

int64_t sysv_semop(int semid, uintptr_t sops, uint64_t nsops) {
  return sysv_semtimedop(semid, sops, nsops, 0);
}

int64_t sysv_semctl(int semid, int semnum, int cmd, uintptr_t arg) {
  if (Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(g_lock);
  SemSet* s = sem_by_id(semid);
  if (s == nullptr || s->removed) {
    return -DAVEOS_EINVAL;
  }
  if (cmd == kIpcStat) {
    if (arg == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_ok(s->perm, false)) {
      return -DAVEOS_EACCES;
    }
    SemidDs ds{};
    ds.sem_perm = s->perm;
    ds.sem_otime = s->otime;
    ds.sem_ctime = s->ctime;
    ds.sem_nsems = static_cast<uint64_t>(s->nsems);
    if (!UAccess::copyout(arg, &ds, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (cmd == kIpcSet) {
    if (arg == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_owner(s->perm)) {
      return -DAVEOS_EPERM;
    }
    SemidDs ds{};
    if (!UAccess::copyin(&ds, arg, sizeof(ds))) {
      return -DAVEOS_EFAULT;
    }
    s->perm.uid = ds.sem_perm.uid;
    s->perm.gid = ds.sem_perm.gid;
    s->perm.mode = (s->perm.mode & ~0777u) | (ds.sem_perm.mode & 0777u);
    s->ctime = now_sec();
    return 0;
  }
  if (cmd == kIpcRmid) {
    if (!ipc_owner(s->perm)) {
      return -DAVEOS_EPERM;
    }
    s->removed = true;
    s->key = kIpcPrivate;
    wake_all(s->wait);
    sem_maybe_free(s);
    return 0;
  }
  if (cmd == kGetall) {
    if (arg == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_ok(s->perm, false)) {
      return -DAVEOS_EACCES;
    }
    if (!UAccess::copyout(arg, s->val,
                          static_cast<size_t>(s->nsems) * sizeof(uint16_t))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (cmd == kSetall) {
    if (arg == 0) {
      return -DAVEOS_EFAULT;
    }
    if (!ipc_ok(s->perm, true) || !ipc_owner(s->perm)) {
      if (!ipc_ok(s->perm, true)) {
        return -DAVEOS_EACCES;
      }
    }
    uint16_t tmp[kSysvSemmsl];
    if (!UAccess::copyin(tmp, arg,
                         static_cast<size_t>(s->nsems) * sizeof(uint16_t))) {
      return -DAVEOS_EFAULT;
    }
    for (int i = 0; i < s->nsems; i++) {
      if (tmp[i] > kSysvSemvmx) {
        return -DAVEOS_ERANGE;
      }
    }
    memcpy(s->val, tmp, static_cast<size_t>(s->nsems) * sizeof(uint16_t));
    s->ctime = now_sec();
    wake_all(s->wait);
    return 0;
  }
  if (semnum < 0 || semnum >= s->nsems) {
    return -DAVEOS_EINVAL;
  }
  if (cmd == kGetval) {
    if (!ipc_ok(s->perm, false)) {
      return -DAVEOS_EACCES;
    }
    return s->val[semnum];
  }
  if (cmd == kGetpid) {
    if (!ipc_ok(s->perm, false)) {
      return -DAVEOS_EACCES;
    }
    return s->pid[semnum];
  }
  if (cmd == kGetncnt) {
    return s->ncnt[semnum];
  }
  if (cmd == kGetzcnt) {
    return s->zcnt[semnum];
  }
  if (cmd == kSetval) {
    if (!ipc_ok(s->perm, true)) {
      return -DAVEOS_EACCES;
    }
    int value = static_cast<int>(arg);
    if (value < 0 || value > kSysvSemvmx) {
      return -DAVEOS_ERANGE;
    }
    s->val[semnum] = static_cast<uint16_t>(value);
    s->pid[semnum] =
        Process::current != nullptr ? static_cast<int32_t>(Process::current->id)
                                    : 0;
    s->ctime = now_sec();
    wake_all(s->wait);
    return 0;
  }
  return -DAVEOS_EINVAL;
}

void sysvipc_on_fork(Process* parent, Process* child) {
  if (parent == nullptr || child == nullptr) {
    return;
  }
  MutexGuard g(g_lock);
  for (int i = 0; i < kAttachCap; i++) {
    if (g_attach[i].proc != parent) {
      continue;
    }
    Attach* slot = attach_slot();
    if (slot == nullptr) {
      return;
    }
    *slot = g_attach[i];
    slot->proc = child;
    for (int j = 0; j < kSysvShmmni; j++) {
      if (g_shm[j].used && g_shm[j].id == slot->shmid) {
        g_shm[j].nattch++;
        break;
      }
    }
  }
}

void sysvipc_on_exit(Process* p) {
  if (p == nullptr) {
    return;
  }
  MutexGuard g(g_lock);
  for (int i = 0; i < kAttachCap; i++) {
    if (g_attach[i].proc == p) {
      drop_attach(&g_attach[i]);
    }
  }
}

void sysvipc_note_unmap(Process* p, uintptr_t start, uintptr_t end) {
  if (p == nullptr || end <= start) {
    return;
  }
  MutexGuard g(g_lock);
  for (int i = 0; i < kAttachCap; i++) {
    if (g_attach[i].proc != p) {
      continue;
    }
    uintptr_t a0 = g_attach[i].addr;
    uintptr_t a1 = a0 + g_attach[i].size;
    if (start < a1 && end > a0) {
      drop_attach(&g_attach[i]);
    }
  }
}

size_t sysvipc_format_shm(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = append(
      buf, buflen, 0,
      "       key      shmid perms                  size  cpid  lpid nattch"
      "   uid   gid  cuid  cgid      atime      dtime      ctime"
      "                   rss                  swap\n");
  MutexGuard g(g_lock);
  for (int i = 0; i < kSysvShmmni; i++) {
    if (!g_shm[i].used || g_shm[i].removed) {
      continue;
    }
    char line[256];
    int n = snprintf(
        line, sizeof(line),
        "%10d %10d  %4o %21llu %5d %5d %6d %5u %5u %5u %5u %10lld %10lld "
        "%10lld %21llu %21d\n",
        g_shm[i].key, g_shm[i].id, g_shm[i].perm.mode & 0777u,
        static_cast<unsigned long long>(g_shm[i].size), g_shm[i].cpid,
        g_shm[i].lpid, g_shm[i].nattch, g_shm[i].perm.uid, g_shm[i].perm.gid,
        g_shm[i].perm.cuid, g_shm[i].perm.cgid,
        static_cast<long long>(g_shm[i].atime),
        static_cast<long long>(g_shm[i].dtime),
        static_cast<long long>(g_shm[i].ctime),
        static_cast<unsigned long long>(g_shm[i].size), 0);
    if (n > 0) {
      used = append(buf, buflen, used, line);
    }
  }
  return used;
}

size_t sysvipc_format_msg(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = append(
      buf, buflen, 0,
      "       key      msqid perms      cbytes       qnum lspid lrpid   uid"
      "   gid  cuid  cgid      stime      rtime      ctime\n");
  MutexGuard g(g_lock);
  for (int i = 0; i < kSysvMsgmni; i++) {
    if (!g_msg[i].used || g_msg[i].removed) {
      continue;
    }
    char line[256];
    int n = snprintf(
        line, sizeof(line),
        "%10d %10d  %4o %11llu %10llu %5d %5d %5u %5u %5u %5u %10lld %10lld "
        "%10lld\n",
        g_msg[i].key, g_msg[i].id, g_msg[i].perm.mode & 0777u,
        static_cast<unsigned long long>(g_msg[i].cbytes),
        static_cast<unsigned long long>(g_msg[i].qnum), g_msg[i].lspid,
        g_msg[i].lrpid, g_msg[i].perm.uid, g_msg[i].perm.gid,
        g_msg[i].perm.cuid, g_msg[i].perm.cgid,
        static_cast<long long>(g_msg[i].stime),
        static_cast<long long>(g_msg[i].rtime),
        static_cast<long long>(g_msg[i].ctime));
    if (n > 0) {
      used = append(buf, buflen, used, line);
    }
  }
  return used;
}

size_t sysvipc_format_sem(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used =
      append(buf, buflen, 0,
             "       key      semid perms      nsems   uid   gid  cuid  cgid"
             "      otime      ctime\n");
  MutexGuard g(g_lock);
  for (int i = 0; i < kSysvSemmni; i++) {
    if (!g_sem[i].used || g_sem[i].removed) {
      continue;
    }
    char line[256];
    int n = snprintf(
        line, sizeof(line),
        "%10d %10d  %4o %10d %5u %5u %5u %5u %10lld %10lld\n", g_sem[i].key,
        g_sem[i].id, g_sem[i].perm.mode & 0777u, g_sem[i].nsems,
        g_sem[i].perm.uid, g_sem[i].perm.gid, g_sem[i].perm.cuid,
        g_sem[i].perm.cgid, static_cast<long long>(g_sem[i].otime),
        static_cast<long long>(g_sem[i].ctime));
    if (n > 0) {
      used = append(buf, buflen, used, line);
    }
  }
  return used;
}
