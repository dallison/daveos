#include "process.h"

#include "abi.h"
#include "auxv.h"
#include "board.h"
#include "cgroup.h"
#include "cpu.h"
#include "daveos_syscalls.h"
#include "dynload.h"
#include "elf_abi.h"
#include "elf_load.h"
#include "fault.h"
#include "file.h"
#include "filelock.h"
#include "directmap.h"
#include "memacct.h"
#include "pmem.h"
#include "mutex.h"
#include "ns.h"
#include "intc.h"
#include "irqsave.h"
#include "kresult.h"
#include "landlock.h"
#include "seccomp.h"
#include "pgtable.h"
#include "pidfd.h"
#include "signalfd.h"
#include "sysvipc.h"
#include "pmm.h"
#include "safety.h"
#include "pty.h"
#include "uart.h"
#include "procfs.h"
#include "ptrace.h"
#include "random.h"
#include "rlimit.h"
#include "signal.h"
#include "subspace/server.h"
#include "timer.h"
#include "uaccess.h"
#include "uthread.h"
#include "vdso.h"
#include "vfs.h"
#include "vmm.h"

#ifdef DAVEOS_BOARD_RPI4
#include "arm_clock.h"
#endif

#include <elf.h>
#if DAVEOS_CONFIG_BPF
#include <linux/audit.h>
#endif

static_assert(PROC_CAP == DAVEOS_PID_CAP);
static_assert(PROC_MAX_DEFAULT == DAVEOS_PID_MAX_DEFAULT);

#include <memory>
#include <new>
#include <span>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <utility>
#include <vector>

struct SharedFileMap {
  uintptr_t start = 0;
  uintptr_t end = 0;
  size_t file_off = 0;
  /* False when the fd / shmat asked for read-only access: mprotect must not
   * upgrade this mapping to writable. */
  bool may_write = true;
  KRefPtr<Vnode> vn;
  std::unique_ptr<SharedFileMap> next;

  /* unique_ptr deletes `next` recursively. Drain the tail here so a long
   * mapping list cannot overflow the 64 KiB kernel stack. */
  ~SharedFileMap() {
    SharedFileMap* node = next.release();
    while (node != nullptr) {
      SharedFileMap* following = node->next.release();
      delete node;
      node = following;
    }
  }
};

Process::ProcessCurrent Process::current;

Process::~Process() {
  clear_sig_queues();
  clear_timers();
  procfs.retire_fd_dirs(*this);
  CgroupCtl::leave(this);
  finish_exec_memory(true);
  as.destroy();
  leave_mm(mm_);
}

void Process::free_shared_maps() { mm_->shared_maps.reset(); }

KStatus Process::copy_shared_maps_from(const Process* src) {
  free_shared_maps();
  if (src == nullptr) {
    return kok();
  }
  std::unique_ptr<SharedFileMap>* tail = &mm_->shared_maps;
  for (SharedFileMap* s = src->mm_->shared_maps.get(); s != nullptr;
       s = s->next.get()) {
    auto n = std::unique_ptr<SharedFileMap>(new (std::nothrow) SharedFileMap{});
    if (!n) {
      free_shared_maps();
      return kerr(KError::Nomem);
    }
    n->start = s->start;
    n->end = s->end;
    n->file_off = s->file_off;
    n->may_write = s->may_write;
    n->vn = s->vn;
    *tail = std::move(n);
    tail = &(*tail)->next;
  }
  return kok();
}

void Process::trim_shared_maps(uintptr_t start, uintptr_t end) {
  if (end <= start) {
    return;
  }
  std::vector<KRefPtr<Vnode>> to_sync;
  auto note_sync = [&](const KRefPtr<Vnode>& vn) {
    if (!vn || !vn->fs() || !vn->fs()->service_writable()) return;
    for (const auto& cur : to_sync) {
      if (cur.get() == vn.get()) return;
    }
    to_sync.push_back(vn);
  };
  std::unique_ptr<SharedFileMap>* link = &mm_->shared_maps;
  while (*link != nullptr) {
    SharedFileMap* m = link->get();
    if (m->end <= start || m->start >= end) {
      link = &m->next;
      continue;
    }
    note_sync(m->vn);
    if (m->start >= start && m->end <= end) {
      *link = std::move(m->next);
      continue;
    }
    if (m->start < start && m->end > end) {
      auto right =
          std::unique_ptr<SharedFileMap>(new (std::nothrow) SharedFileMap{});
      if (!right) {
        m->end = start;
        break;
      }
      right->start = end;
      right->end = m->end;
      right->file_off = m->file_off + (end - m->start);
      right->may_write = m->may_write;
      right->vn = m->vn;
      right->next = std::move(m->next);
      m->end = start;
      m->next = std::move(right);
      break;
    }
    if (m->start < start) {
      m->end = start;
      link = &m->next;
      continue;
    }
    size_t cut = end - m->start;
    m->file_off += cut;
    m->start = end;
    link = &m->next;
  }
  for (auto& vn : to_sync) {
    (void)vn->sync_shared_pages();
  }
}

// Under the kernel lock. Reusing the same vnode, address and file offset
// after munmap must not accept a reply for the previous mapping.
static uint64_t next_mapping_id;

struct PrivateFileMap {
  uint64_t id = ++next_mapping_id;
  uintptr_t start = 0;
  uintptr_t end = 0;
  size_t file_off = 0;
  KRefPtr<Vnode> vn;
  KRefPtr<Filesystem::ExecLease> text;
  std::unique_ptr<DaveOsExecProfile> profile;
  std::unique_ptr<uint8_t[]> touch_bits;
  size_t touch_npages = 0;
  std::unique_ptr<PrivateFileMap> next;

  /* Same recursive unique_ptr chain as SharedFileMap. */
  ~PrivateFileMap() {
    PrivateFileMap* node = next.release();
    while (node != nullptr) {
      PrivateFileMap* following = node->next.release();
      delete node;
      node = following;
    }
  }
};

Process::Memory::Memory(Process* first) : owner(first) {}
Process::Memory::~Memory() = default;

void Process::leave_mm(Memory* mm) {
  if (!mm) return;
  if (mm_ == mm) mm_ = nullptr;
  Process** link = &mm->owner;
  while (*link != this) {
    contract_assert(*link != nullptr);
    link = &(*link)->mm_next_;
  }
  *link = mm_next_;
  mm_next_ = nullptr;
  if (!mm->owner) {
    drop_commit();
    delete mm;
  } else if (commit_bytes_ != 0) {
    // The original owner can die while blocked in vfork. Move its charge
    // without releasing/reacquiring the global memory reservation.
    CgroupCtl::mem_delta(this, -static_cast<int64_t>(commit_bytes_));
    mm->owner->commit_bytes_ = commit_bytes_;
    CgroupCtl::mem_delta(mm->owner, static_cast<int64_t>(commit_bytes_));
    commit_bytes_ = 0;
  }
}

void Process::finish_exec_memory(bool commit) {
  if (!exec_old_mm_) return;
  Memory* old = exec_old_mm_;
  exec_old_mm_ = nullptr;
  if (commit) {
    leave_mm(old);
  } else {
    // The uncommitted image is private. Our link in the original list
    // and its memory charge are unchanged until commit.
    Memory* failed = mm_;
    mm_ = old;
    as.swap(exec_old_as_);
    as.activate();
    delete failed;
  }
  exec_old_as_.destroy();
}

void Process::free_private_maps() { mm_->private_maps.reset(); }

KStatus Process::copy_private_maps_from(const Process* src) {
  free_private_maps();
  if (src == nullptr) {
    return kok();
  }
  std::unique_ptr<PrivateFileMap>* tail = &mm_->private_maps;
  for (PrivateFileMap* s = src->mm_->private_maps.get(); s != nullptr;
       s = s->next.get()) {
    auto n =
        std::unique_ptr<PrivateFileMap>(new (std::nothrow) PrivateFileMap{});
    if (!n) {
      free_private_maps();
      return kerr(KError::Nomem);
    }
    n->start = s->start;
    n->end = s->end;
    n->file_off = s->file_off;
    n->vn = s->vn;
    n->text = s->text;
    *tail = std::move(n);
    tail = &(*tail)->next;
  }
  return kok();
}

void Process::trim_private_maps(uintptr_t start, uintptr_t end) {
  if (end <= start) {
    return;
  }
  std::unique_ptr<PrivateFileMap>* link = &mm_->private_maps;
  while (*link != nullptr) {
    PrivateFileMap* m = link->get();
    if (m->end <= start || m->start >= end) {
      link = &m->next;
      continue;
    }
    if (m->start >= start && m->end <= end) {
      *link = std::move(m->next);
      continue;
    }
    if (m->start < start && m->end > end) {
      auto right =
          std::unique_ptr<PrivateFileMap>(new (std::nothrow) PrivateFileMap{});
      if (!right) {
        m->end = start;
        return;
      }
      right->id = m->id;
      right->start = end;
      right->end = m->end;
      right->file_off = m->file_off + (end - m->start);
      right->vn = m->vn;
      right->text = m->text;
      right->next = std::move(m->next);
      m->end = start;
      m->next = std::move(right);
      return;
    }
    if (m->start < start) {
      m->end = start;
      link = &m->next;
      continue;
    }
    size_t cut = end - m->start;
    m->file_off += cut;
    m->start = end;
    link = &m->next;
  }
}

KStatus Process::remember_private_file(uintptr_t start, uintptr_t end,
                                       size_t file_off, Vnode* vn) {
  if (vn == nullptr || end <= start) {
    return kerr(KError::Inval);
  }
  auto n =
      std::unique_ptr<PrivateFileMap>(new (std::nothrow) PrivateFileMap{});
  if (!n) {
    return kerr(KError::Nomem);
  }
  n->start = start;
  n->end = end;
  n->file_off = file_off;
  n->vn = KRefPtr<Vnode>::share(vn);
  n->next = std::move(mm_->private_maps);
  mm_->private_maps = std::move(n);
  return kok();
}

namespace {

/* Copy one file page into a fresh frame. A short read leaves zeros. */
KStatus fill_file_page(Vnode* vn, size_t file_off, void* kpage) {
  memset(kpage, 0, PAGE_SIZE);
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    auto n = vn->fs()->read_kernel(vn->fs_id(), file_off, kpage, PAGE_SIZE);
    if (!n) {
      return kerr(n.error());
    }
    return kok();
  }
  if (vn->has_shm_pages()) {
    size_t page_i = file_off / PAGE_SIZE;
    size_t page_off = file_off % PAGE_SIZE;
    void* src = vn->shm_page(page_i);
    size_t copy = 0;
    if (src != nullptr && file_off < vn->size()) {
      copy = vn->size() - file_off;
      if (copy > PAGE_SIZE - page_off) {
        copy = PAGE_SIZE - page_off;
      }
      memcpy(kpage, static_cast<uint8_t*>(src) + page_off, copy);
    }
    return kok();
  }
  auto bytes = vn->bytes();
  if (file_off < bytes.size()) {
    size_t copy = bytes.size() - file_off;
    if (copy > PAGE_SIZE) {
      copy = PAGE_SIZE;
    }
    if (copy > 0) {
      memcpy(kpage, bytes.data() + file_off, copy);
    }
  }
  return kok();
}

PrivateFileMap* file_mapping(const Process& proc, uintptr_t va) {
  for (auto* it = proc.mm_->private_maps.get(); it != nullptr; it = it->next.get()) {
    if (va >= it->start && va < it->end) {
      return it;
    }
  }
  return nullptr;
}

/* Read ahead within the same RX mapping. Every deferred page is entirely
 * file-backed. A fragmented PMM or a speculative I/O failure must not
 * prevent a single-page fault from succeeding. */
KStatus fault_text(Process& proc, PrivateFileMap& m, uintptr_t fault, unsigned prot,
                   bool instruction, bool record_touch, uintptr_t clip_end,
                   uint32_t trace_tid) {
  auto& as = proc.as;
  auto pin = m.text;
  const auto mapping_id = m.id;
  const size_t fault_off = m.file_off + (fault - m.start);
  uintptr_t va = fault;
  uintptr_t end = fault + PAGE_SIZE;
  if (prot == VMM_PAGE_RX_EL0 && !proc.mm_->policy.lock_on_fault) {
    /* Aligned windows cover jumps in both directions. Constructor code
     * is more scattered than the tables read by the dynamic linker. */
    constexpr size_t bulk = 16 * PAGE_SIZE;
    static_assert((bulk & (bulk - 1)) == 0 && bulk >= 2 * PAGE_SIZE);
    const size_t window = instruction ? bulk / 2 : bulk;
    if (clip_end != 0) {
      /* Prefault asked for an exact run. Fill forward in bulk chunks and
       * stay inside that run so SD reads do not pull unused neighbors. */
      uintptr_t limit = clip_end < m.end ? clip_end : m.end;
      if (limit > fault + window) {
        limit = fault + window;
      }
      while (end < limit && !as.mapped(end) && as.prot_at(end) == prot) {
        end += PAGE_SIZE;
      }
    } else {
      uintptr_t lo = fault & ~(window - 1u);
      while (va > lo && va > m.start && !as.mapped(va - PAGE_SIZE) &&
             as.prot_at(va - PAGE_SIZE) == prot) {
        va -= PAGE_SIZE;
      }
      while (end < lo + window && end < m.end && !as.mapped(end) &&
             as.prot_at(end) == prot) {
        end += PAGE_SIZE;
      }
    }
  }
  const bool profile = m.profile != nullptr;
  const uint64_t begin = profile ? timer.count() : 0;
  uint64_t alloc_ticks = 0;
  uint64_t read_ticks = 0;
  for (;;) {
    const size_t pages = (end - va) / PAGE_SIZE;
    const size_t off = fault_off - (fault - va);
    uint64_t start = profile ? timer.count() : 0;
    auto run = pmm.alloc_contiguous(pages, PageUse::User, false);
    if (profile) {
      alloc_ticks += timer.count() - start;
    }
    if (!run) {
      if (pages == 1) {
        return kerr(KError::Nomem);
      }
      va = fault;
      end = fault + PAGE_SIZE;
      continue;
    }
    auto* base = static_cast<uint8_t*>(*run);
    size_t bytes = pages * PAGE_SIZE;
    size_t pinned = 0;
    while (pinned < pages && kmap_frame(base + pinned * PAGE_SIZE)) {
      ++pinned;
    }
    /* I/O may sleep; keep the counts local until we revalidate the map. */
    Filesystem::ReadStats blocks{};
    start = profile ? timer.count() : 0;
    auto n = pinned == pages ? pin->read(off, base, bytes, profile ? &blocks : nullptr)
                             : kerr_t<size_t>(KError::Fault);
    for (size_t i = 0; i < pinned; ++i) {
      kunmap_frame(base + i * PAGE_SIZE);
    }
    if (profile) {
      read_ticks += timer.count() - start;
    }
    // A sibling of the stopped task can exit_group while its debugger
    // sleeps. The file pin keeps the bytes alive, not proc or its mm.
    if (trace_tid && !Ptrace::owns_stop(trace_tid, &proc)) {
      for (size_t i = 0; i < pages; ++i) pmm.free(base + i * PAGE_SIZE);
      return kerr(KError::Fault);
    }
    if (!n || *n != bytes) {
      for (size_t i = 0; i < pages; ++i) {
        pmm.free(base + i * PAGE_SIZE);
      }
      if (pages == 1) {
        return kerr(n ? KError::Fault : n.error());
      }
      va = fault;
      end = fault + PAGE_SIZE;
      continue;
    }

    /* Disk I/O can sleep. Recheck the map and permissions before publishing
     * any frames; another thread may have faulted or unmapped this range. */
    auto* current = file_mapping(proc, fault);
    if (current && current->id != mapping_id) current = nullptr;
    KStatus result = kok();
    /* Install the faulting page before any speculative neighbors. */
    const size_t required = (fault - va) / PAGE_SIZE;
    for (size_t j = 0; j < pages; ++j) {
      size_t i = (required + j) % pages;
      uintptr_t addr = va + i * PAGE_SIZE;
      auto* page = base + i * PAGE_SIZE;
      if (current == nullptr || current->text != pin ||
          addr < current->start || addr >= current->end ||
          current->file_off + (addr - current->start) != off + i * PAGE_SIZE ||
          as.prot_at(addr) != prot) {
        if (j == 0) {
          result = kerr(KError::Fault);
        }
      } else if (result && !as.mapped(addr)) {
        auto st = as.map_page(
            addr, virt_to_phys(reinterpret_cast<uintptr_t>(page)), prot);
        if (st) {
          continue;
        }
        if (j == 0) {
          result = st;
        }
      }
      pmm.free(page);
    }
    if (profile && current != nullptr && current->text == pin &&
        current->profile) {
      auto& stats = *current->profile;
      ++stats.fills;
      stats.bytes += bytes;
      stats.fill_ns += timer.cnt_to_ns(timer.count() - begin);
      stats.alloc_ns += timer.cnt_to_ns(alloc_ticks);
      stats.read_ns += timer.cnt_to_ns(read_ticks);
      stats.cache_hits += blocks.hits;
      stats.cache_misses += blocks.misses;
      /* Demand faults record the whole fill window. Prefault (WILLNEED) must
       * not enlarge the bitmap or regeneration grows without bound. */
      if (record_touch && current->touch_bits && current->touch_npages != 0) {
        for (size_t i = 0; i < pages; ++i) {
          uintptr_t addr = va + i * PAGE_SIZE;
          if (addr < current->start || addr >= current->end) {
            continue;
          }
          size_t page = (addr - current->start) / PAGE_SIZE;
          if (page < current->touch_npages) {
            current->touch_bits[page / 8] =
                static_cast<uint8_t>(current->touch_bits[page / 8] |
                                    (1u << (page % 8)));
          }
        }
      }
    }
    return result;
  }
}

}  // namespace

bool Process::private_file_at(uintptr_t va) const {
  return file_mapping(*this, va) != nullptr;
}

DaveOsExecProfile Process::exec_profile(bool finish) {
  for (auto* m = mm_->private_maps.get(); m != nullptr; m = m->next.get()) {
    if (m->profile) {
      auto stats = *m->profile;
      if (finish) {
        m->profile.reset();
        m->touch_bits.reset();
        m->touch_npages = 0;
      }
      return stats;
    }
  }
  return {};
}

KResult<size_t> Process::exec_touchmap(uintptr_t user_buf, size_t cap) {
  for (auto* m = mm_->private_maps.get(); m != nullptr; m = m->next.get()) {
    if (!m->profile || !m->touch_bits || m->touch_npages == 0) {
      continue;
    }
    DaveOsExecTouchmap hdr{
        .map_start = m->start,
        .map_end = m->end,
        .npages = m->touch_npages,
        .nbytes = (m->touch_npages + 7) / 8,
    };
    size_t total = sizeof(hdr) + static_cast<size_t>(hdr.nbytes);
    if (cap < total) {
      return kerr_t<size_t>(KError::Inval);
    }
    if (!UAccess::copyout(user_buf, &hdr, sizeof(hdr))) {
      return kerr_t<size_t>(KError::Fault);
    }
    if (!UAccess::copyout(user_buf + sizeof(hdr), m->touch_bits.get(),
                          static_cast<size_t>(hdr.nbytes))) {
      return kerr_t<size_t>(KError::Fault);
    }
    return total;
  }
  return kerr_t<size_t>(KError::Inval);
}

KStatus Process::prefault_files(uintptr_t start, uintptr_t end, bool text_only) {
  if (start >= end) {
    return kok();
  }
  uintptr_t cursor = start & ~(PAGE_SIZE - 1u);
  while (cursor < end) {
    /* The list is not sorted. Snapshot bounds only, never keep an iterator
     * over blocking I/O. Skip holes rather than walking a user-sized span. */
    uintptr_t lo = end;
    uintptr_t hi = end;
    for (auto* m = mm_->private_maps.get(); m != nullptr; m = m->next.get()) {
      if (m->end <= cursor || m->start >= lo || (text_only && !m->text)) {
        continue;
      }
      lo = m->start > cursor ? m->start : cursor;
      hi = m->end < end ? m->end : end;
    }
    for (uintptr_t va = lo; va < hi; va += PAGE_SIZE) {
      if (!as.mapped(va)) {
        if (auto st = ensure_file_page(va, false); !st) {
          return st;
        }
      }
    }
    cursor = hi;
  }
  return kok();
}

KStatus Process::ensure_file_page(uintptr_t va, bool writing, bool instruction,
                                  bool record_touch, uintptr_t clip_end,
                                  uint32_t trace_tid) {
  va &= ~(PAGE_SIZE - 1u);
  auto* m = file_mapping(*this, va);
  if (m == nullptr || !m->vn) {
    return kerr(KError::Fault);
  }
  unsigned prot = as.prot_at(va);
  if (prot == 0 || prot == VMM_PAGE_NONE_EL0) {
    return kerr(KError::Fault);
  }
  if (writing && !vmm_prot_wants_write(prot)) {
    return kerr(KError::Fault);
  }
  if (as.mapped(va)) {
    return kok();
  }
  if (m->text) {
    if (auto st = fault_text(*this, *m, va, prot, instruction, record_touch,
                             clip_end, trace_tid);
        !st) {
      return st;
    }
    return mm_->policy.lock_on_fault ? note_onfault_lock(va) : kok();
  }
  auto page = pmm.alloc(PageUse::User);
  if (!page) {
    return kerr(KError::Nomem);
  }
  size_t file_off = m->file_off + static_cast<size_t>(va - m->start);
  const auto mapping_id = m->id;
  auto vn = m->vn;
  auto* mapped = kmap_frame(*page);
  if (!mapped) {
    pmm.free(*page);
    return kerr(KError::Fault);
  }
  auto fill = fill_file_page(vn.get(), file_off, mapped);
  // Safety builds recognize the pin by PageUse::User. Release it before
  // any stale-reply or error path can return this frame to the allocator.
  kunmap_frame(*page);
  if (!fill) {
    pmm.free(*page);
    return fill;
  }
  if (trace_tid && !Ptrace::owns_stop(trace_tid, this)) {
    pmm.free(*page);
    return kerr(KError::Fault);
  }
  // A sibling can change the shared address space during any file read.
  m = file_mapping(*this, va);
  if (!m || m->id != mapping_id || m->vn != vn ||
      m->file_off + (va - m->start) != file_off || as.prot_at(va) != prot) {
    pmm.free(*page);
    return kerr(KError::Fault);
  }
  if (as.mapped(va)) {
    pmm.free(*page);
    return kok();
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  if (auto st = as.map_page(va, pa, prot); !st) {
    pmm.free(*page);
    return st;
  }
  if (mm_->policy.lock_on_fault) {
    if (auto st = note_onfault_lock(va); !st) {
      return st;
    }
  }
  return kok();
}

VmmFault Process::handle_user_fault(uintptr_t far, uint64_t esr) {
  uintptr_t va = far & ~(PAGE_SIZE - 1u);
  if (!as.mapped(va) && private_file_at(va)) {
    unsigned prot = as.prot_at(va);
    bool exec = fault_is_exec(esr);
    bool write = fault_is_write(esr);
    bool allow = false;
    if (exec) {
      allow = prot == VMM_PAGE_RX_EL0 || prot == VMM_PAGE_RWX_EL0;
    } else if (write) {
      allow = vmm_prot_wants_write(prot);
    } else {
      allow = prot != 0 && prot != VMM_PAGE_NONE_EL0;
    }
    if (!allow) {
      return VmmFault::Fatal;
    }
    if (auto st = ensure_file_page(va, write, exec); !st) {
      return st.error() == KError::Nomem ? VmmFault::Oom : VmmFault::Fatal;
    }
    return VmmFault::Handled;
  }
  return as.handle_fault(far, esr, vm_policy());
}

KStatus Process::account_new_charge() {
  Process* owner = mm_->owner;
  size_t now = as.committed();
  if (now < owner->commit_bytes_) {
    size_t sub = owner->commit_bytes_ - now;
    memacct::release(sub);
    owner->commit_bytes_ = now;
    CgroupCtl::mem_delta(owner, -static_cast<int64_t>(sub));
    return kok();
  }
  size_t add = now - owner->commit_bytes_;
  if (add == 0) {
    return kok();
  }
  if (!CgroupCtl::mem_allows(owner, add)) {
    return kerr(KError::Nomem);
  }
  if (!memacct::try_charge(add)) {
    return kerr(KError::Nomem);
  }
  owner->commit_bytes_ = now;
  CgroupCtl::mem_delta(owner, static_cast<int64_t>(add));
  return kok();
}

void Process::sync_commit_down() {
  Process* owner = mm_->owner;
  size_t now = as.committed();
  if (owner->commit_bytes_ > now) {
    size_t sub = owner->commit_bytes_ - now;
    memacct::release(sub);
    owner->commit_bytes_ = now;
    CgroupCtl::mem_delta(owner, -static_cast<int64_t>(sub));
  }
}

void Process::drop_commit() {
  if (commit_bytes_ > 0) {
    CgroupCtl::mem_delta(this, -static_cast<int64_t>(commit_bytes_));
    memacct::release(commit_bytes_);
    commit_bytes_ = 0;
  }
}

void Process::drop_mapping(uintptr_t start, uintptr_t end) {
  if (end <= start) {
    return;
  }
  trim_shared_maps(start, end);
  trim_private_maps(start, end);
  size_t unlocked = 0;
  (void)as.unlock_range(start, end - start, &unlocked);
  if (unlocked > 0) {
    uint64_t sub = unlocked * PAGE_SIZE;
    if (mm_->locked >= sub) {
      mm_->locked -= sub;
    } else {
      mm_->locked = 0;
    }
  }
  as.forget_vma(start, end);
  as.unmap_range(start, end - start);
  sync_commit_down();
  sysvipc_note_unmap(this, start, end);
}

KStatus Process::remember_shared_file(uintptr_t start, uintptr_t end,
                                      size_t file_off, Vnode* vn,
                                      bool may_write) {
  if (end <= start) {
    return kerr(KError::Inval);
  }
  auto n = std::unique_ptr<SharedFileMap>(new (std::nothrow) SharedFileMap{});
  if (!n) {
    return kerr(KError::Nomem);
  }
  n->start = start;
  n->end = end;
  n->file_off = file_off;
  n->may_write = may_write;
  n->vn = KRefPtr<Vnode>::share(vn);
  n->next = std::move(mm_->shared_maps);
  mm_->shared_maps = std::move(n);
  return kok();
}

bool Process::writable_shared_file(const Vnode* vn) const {
  if (vn == nullptr) {
    return false;
  }
  for (const SharedFileMap* m = mm_->shared_maps.get(); m != nullptr;
       m = m->next.get()) {
    if (m->vn.get() != vn) {
      continue;
    }
    for (uintptr_t va = m->start; va < m->end; va += PAGE_SIZE) {
      if (vmm_prot_wants_write(as.prot_at(va))) {
        return true;
      }
    }
  }
  return false;
}

namespace {
size_t g_pid_max = PROC_MAX_DEFAULT;
uint32_t g_procs_created = 0;
/* Next alloc starts at g_last_pid + 1 and wraps to 1 only past pid_max. */
uint32_t g_last_pid = 0;
/*
 * Bit (id - 1) is set from alloc until the process is reaped, including
 * the gap before the Process is published. Namespace-scope, BSS-zeroed.
 */
constexpr size_t kPidWordCount = (DAVEOS_PID_CAP + 63) / 64;
uint64_t g_pid_inuse[kPidWordCount];
/* Single console foreground process group (virtio-console / PL011). */
uint32_t g_console_fg_pgid = 0;

/* Foreground group of a controlling terminal: the console global, or the
 * per-pair slot of a pty slave. Null for any other device. */
uint32_t* fg_slot_of(uint32_t rdev) {
  return rdev == VFS_RDEV_CONSOLE ? &g_console_fg_pgid : pty_fg_slot(rdev);
}

uint32_t fg_of_ctty(uint32_t rdev) {
  uint32_t* slot = fg_slot_of(rdev);
  return slot != nullptr ? *slot : 0;
}

/* POSIX TOSTOP: background writes raise SIGTTOU only when this is set. */
bool tostop_of_ctty(uint32_t rdev) {
  if (rdev == VFS_RDEV_CONSOLE) {
    return console_tostop();
  }
  return pty_tostop(rdev);
}

void mark_stopped(Process* p, int sig) {
  p->state = PROC_STOPPED;
  p->stop_sig_ = sig;
  p->stop_wait_reported_ = false;
  p->cont_wait_pending_ = false;
}

/* Wake a parent blocked in waitpid/waitid for a still-live child event. */
bool wake_wait_parent(Process* child, int status, int si_code) {
  Process* parent = child->parent;
  if (parent == nullptr) {
    return false;
  }
  Thread* waiter = nullptr;
  uintptr_t uaddr = 0;
  uintptr_t infop = 0;
  uint32_t pid = 0;
  {
    IrqSave lock;
    if (parent->wait_thread == nullptr) {
      return false;
    }
    if (parent->wait_pid != 0 && parent->wait_pid != child->id) {
      return false;
    }
    const int opts = parent->wait_options;
    if (si_code == DAVEOS_CLD_STOPPED && (opts & DAVEOS_WUNTRACED) == 0) {
      return false;
    }
    if (si_code == DAVEOS_CLD_CONTINUED && (opts & DAVEOS_WCONTINUED) == 0) {
      return false;
    }
    pid = Ns::pid_in(child, parent->ns_.pid.get());
    uaddr = parent->wait_status_uaddr;
    infop = parent->wait_infop_uaddr;
    waiter = parent->wait_thread;
    parent->wait_thread = nullptr;
    parent->wait_status_uaddr = 0;
    parent->wait_infop_uaddr = 0;
    parent->wait_pid = 0;
    parent->wait_options = 0;
  }
  if (uaddr != 0 || infop != 0) {
    Process* saved = Process::current;
    Process::current = parent;
    if (parent->as.root != nullptr) {
      parent->as.activate();
    }
    if (uaddr != 0) {
      (void)UAccess::copyout(uaddr, &status, sizeof(status));
    }
    if (infop != 0) {
      DaveosSiginfo info{};
      info.si_signo = DAVEOS_SIGCHLD;
      info.si_code = si_code;
      info.si_pid = static_cast<int32_t>(pid);
      if (si_code == DAVEOS_CLD_STOPPED || si_code == DAVEOS_CLD_CONTINUED) {
        info.si_status = child->stop_sig_;
      } else if (daveos_wait_signaled(status)) {
        info.si_code = DAVEOS_CLD_KILLED;
        info.si_status = daveos_wait_term_sig(status);
      } else {
        info.si_code = DAVEOS_CLD_EXITED;
        info.si_status = daveos_wait_exit_code(status);
      }
      (void)UAccess::copyout(infop, &info, sizeof(info));
    }
    Process::current = saved;
    if (saved != nullptr && saved->as.root != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }
  thread_complete_io(*waiter, infop != 0 ? int64_t{0}
                                        : static_cast<int64_t>(pid));
  scheduler.wake(*waiter);
  return true;
}

bool cancel_proc_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* p = static_cast<Process*>(ctx);
  IrqSave lock;
  if (p->wait_thread != t) {
    return false;
  }
  p->wait_thread = nullptr;
  p->wait_status_uaddr = 0;
  p->wait_infop_uaddr = 0;
  p->wait_pid = 0;
  p->wait_options = 0;
  return true;
}

bool cancel_thread_join_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* target = static_cast<Thread*>(ctx);
  IrqSave lock;
  if (target->joiner != t) {
    return false;
  }
  target->joiner = nullptr;
  target->join_result_uaddr = 0;
  return true;
}

bool cancel_addr_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)ctx;
  (void)partial_out;
  IrqSave lock;
  if (t->addr_wait_addr == 0) {
    return false;
  }
  t->addr_wait_addr = 0;
  t->io_timed = 0;
  return true;
}
}  // namespace

void Process::init_rlimits() {
  rlimit_defaults(rlimits, scheduler.threads_max());
  rlimits[DAVEOS_RLIMIT_NOFILE].hard = FdTable::nr_open();
  if (rlimits[DAVEOS_RLIMIT_NOFILE].soft >
      rlimits[DAVEOS_RLIMIT_NOFILE].hard) {
    rlimits[DAVEOS_RLIMIT_NOFILE].soft = rlimits[DAVEOS_RLIMIT_NOFILE].hard;
  }
  fds.set_nofile(static_cast<size_t>(rlimits[DAVEOS_RLIMIT_NOFILE].soft));
}

namespace {
/* Forward decl: defined with the other uid accounting helpers below. */
size_t uid_sigpending_held(uint32_t ruid);
}  // namespace

bool Process::sigpending_try_charge() {
  IrqSave lock;
  uint64_t soft = rlimits[DAVEOS_RLIMIT_SIGPENDING].soft;
  if (soft != DAVEOS_RLIM_INFINITY) {
    if (uid_sigpending_held(uid()) >= static_cast<size_t>(soft)) {
      return false;
    }
  }
  sigpending_held_++;
  return true;
}

void Process::sigpending_uncharge() {
  IrqSave lock;
  if (sigpending_held_ > 0) {
    sigpending_held_--;
  }
}

namespace {

/*
 * Global C++ constructors do not run from boot.S, so the table is heap-
 * allocated in Process::init(). pid N is slot N-1 (dense slots with nullable
 * unique_ptr holes). Live ceiling is g_pid_max (default PROC_MAX_DEFAULT).
 * Ids are issued from one past the last allocated pid and wrap to 1 only
 * after pid_max, so a free low pid is not recycled while a higher id is
 * still unused. Process::current / parent links are non-owning observers.
 */
using ProcTable = std::vector<KRefPtr<Process>>;
ProcTable* proc_table;

/* Non-owning: the process that adopts orphans (init). Null when none. */
Process* init_reaper = nullptr;
/* Set when a parentless zombie exists that no waiter will ever reap. */
bool orphan_zombie_pending = false;

size_t Process::live_count() {
  IrqSave lock;
  if (proc_table == nullptr) {
    return 0;
  }
  size_t n = 0;
  for (size_t i = 0; i < proc_table->size(); i++) {
    if ((*proc_table)[i]) {
      n++;
    }
  }
  return n;
}

size_t proc_live_count() { return Process::live_count(); }

/* Tasks that count against RLIMIT_NPROC for |ruid|: every non-exited user
 * thread, and a zombie that no longer has one (it still occupies a pid). */
size_t nproc_tasks(uint32_t ruid) {
  IrqSave lock;
  if (proc_table == nullptr) {
    return 0;
  }
  size_t n = 0;
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p == nullptr || p->uid() != ruid) {
      continue;
    }
    size_t threads = 0;
    for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
      if ((t->uflags & THREAD_UF_EXITED) == 0) {
        threads++;
      }
    }
    n += threads > 0 ? threads : 1;
  }
  return n;
}

bool nproc_blocked(const Process* p) {
  if (p == nullptr) {
    return true;
  }
  uint64_t soft = p->rlimits[DAVEOS_RLIMIT_NPROC].soft;
  if (soft == DAVEOS_RLIM_INFINITY) {
    return false;
  }
  return nproc_tasks(p->uid()) >= static_cast<size_t>(soft);
}

/* Queued signal values + POSIX timers held by processes with |ruid|. */
size_t uid_sigpending_held(uint32_t ruid) {
  IrqSave lock;
  if (proc_table == nullptr) {
    return 0;
  }
  size_t n = 0;
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p == nullptr || p->uid() != ruid) {
      continue;
    }
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      continue;
    }
    n += p->sigpending_held_;
  }
  return n;
}

bool pid_taken(uint32_t id) {
  const size_t bit = static_cast<size_t>(id) - 1u;
  return (g_pid_inuse[bit >> 6] >> (bit & 63u)) & 1ull;
}

void pid_set(uint32_t id) {
  const size_t bit = static_cast<size_t>(id) - 1u;
  g_pid_inuse[bit >> 6] |= 1ull << (bit & 63u);
}

void pid_unset(uint32_t id) {
  const size_t bit = static_cast<size_t>(id) - 1u;
  g_pid_inuse[bit >> 6] &= ~(1ull << (bit & 63u));
}

/* True when some handed-out id is above |n| (live or not yet published). */
bool pid_inuse_above(size_t n) {
  if (n >= DAVEOS_PID_CAP) {
    return false;
  }
  /* Bit (id - 1) covers id, so the first id above n is bit n. */
  const size_t bit = n;
  const size_t word = bit >> 6;
  const unsigned shift = static_cast<unsigned>(bit & 63u);
  if ((g_pid_inuse[word] & (~0ull << shift)) != 0) {
    return true;
  }
  for (size_t w = word + 1; w < kPidWordCount; w++) {
    if (g_pid_inuse[w] != 0) {
      return true;
    }
  }
  return false;
}

uint32_t proc_alloc_id() {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  uint32_t prev = g_last_pid;
  for (size_t n = 0; n < g_pid_max; n++) {
    uint32_t id = prev + 1u;
    if (id == 0 || static_cast<size_t>(id) > g_pid_max) {
      id = 1;
    }
    prev = id;
    const size_t idx = static_cast<size_t>(id) - 1u;
    const bool slot_busy = idx < proc_table->size() && (*proc_table)[idx];
    if (pid_taken(id) || slot_busy) {
      continue;
    }
    pid_set(id);
    g_last_pid = id;
    return id;
  }
  return 0;
}

/* Drop an id that was allocated but never published. A published process
 * keeps the bit until proc_table_remove. */
void proc_release_id(uint32_t id) {
  IrqSave lock;
  if (id == 0 || static_cast<size_t>(id) > DAVEOS_PID_CAP) {
    return;
  }
  const size_t idx = static_cast<size_t>(id) - 1u;
  if (proc_table != nullptr && idx < proc_table->size() &&
      (*proc_table)[idx]) {
    return;
  }
  pid_unset(id);
}

/* Releases |id| on scope exit unless a Process now occupies that slot. */
struct PidHold {
  uint32_t id;
  explicit PidHold(uint32_t pid) : id(pid) {}
  ~PidHold() { proc_release_id(id); }
  PidHold(const PidHold&) = delete;
  PidHold& operator=(const PidHold&) = delete;
};

void proc_table_insert(std::unique_ptr<Process> p) {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  contract_assert(p != nullptr);
  const size_t idx = static_cast<size_t>(p->id) - 1u;
  contract_assert(p->id != 0 && idx < g_pid_max);
  contract_assert(pid_taken(p->id));
  while (proc_table->size() <= idx) {
    proc_table->emplace_back();
  }
  contract_assert(!(*proc_table)[idx]);
  (*proc_table)[idx] = KRefPtr<Process>::adopt(p.release());
  g_procs_created++;
}

void proc_table_remove(Process* p) {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  contract_assert(p != nullptr);
  const size_t idx = static_cast<size_t>(p->id) - 1u;
  contract_assert(p->id != 0 && idx < proc_table->size());
  contract_assert((*proc_table)[idx].get() == p);
  const uint32_t id = p->id;
  (*proc_table)[idx].reset();
  pid_unset(id);
}

Process* proc_find(uint32_t pid) {
  IrqSave lock;
  if (pid == 0 || proc_table == nullptr ||
      static_cast<size_t>(pid) > proc_table->size()) {
    return nullptr;
  }
  return (*proc_table)[static_cast<size_t>(pid) - 1u].get();
}

Process* Process::find(uint32_t pid) { return proc_find(pid); }

size_t Process::pid_max() { return g_pid_max; }

size_t Process::pid_slots() {
  return proc_table == nullptr ? 0 : proc_table->size();
}

uint32_t Process::procs_created() { return g_procs_created; }

uint32_t Process::last_pid() { return g_last_pid; }

KStatus Process::set_pid_max(size_t n) {
  IrqSave lock;
  if (n == 0 || n > PROC_CAP) {
    return kerr(KError::Inval);
  }
  if (proc_table != nullptr) {
    size_t live = 0;
    for (size_t i = 0; i < proc_table->size(); i++) {
      if ((*proc_table)[i]) {
        live++;
        if ((*proc_table)[i]->id > n) {
          return kerr(KError::Inval);
        }
      }
    }
    if (live > n) {
      return kerr(KError::Inval);
    }
  }
  /* An id handed out but not yet inserted still owns its number. */
  if (pid_inuse_above(n)) {
    return kerr(KError::Inval);
  }
  g_pid_max = n;
  return kok();
}

KStatus Process::syslimit(int which, uintptr_t new_uaddr, uintptr_t old_uaddr) {
  uint64_t old = 0;
  switch (which) {
    case DAVEOS_LIMIT_PID_MAX:
      old = pid_max();
      break;
    case DAVEOS_LIMIT_THREADS_MAX:
      old = scheduler.threads_max();
      break;
    case DAVEOS_LIMIT_NR_OPEN:
      old = FdTable::nr_open();
      break;
    default:
      return kerr(KError::Inval);
  }
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }
  if (new_uaddr == 0) {
    return kok();
  }
  uint64_t neu = 0;
  if (!UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  switch (which) {
    case DAVEOS_LIMIT_PID_MAX:
      return set_pid_max(static_cast<size_t>(neu));
    case DAVEOS_LIMIT_THREADS_MAX:
      return scheduler.set_threads_max(static_cast<size_t>(neu));
    case DAVEOS_LIMIT_NR_OPEN:
      return FdTable::set_nr_open(static_cast<size_t>(neu));
    default:
      return kerr(KError::Inval);
  }
}

void children_insert(Process* parent, Process* child) {
  IrqSave lock;
  if (parent == nullptr) {
    return;
  }
  child->sibling = parent->children;
  parent->children = child;
}

void children_remove(Process* parent, Process* child) {
  IrqSave lock;
  if (parent == nullptr) {
    return;
  }
  Process** link = &parent->children;
  while (*link != nullptr) {
    if (*link == child) {
      *link = child->sibling;
      child->sibling = nullptr;
      return;
    }
    link = &(*link)->sibling;
  }
}

/*
 * Initial stack pages; further growth is demand-mapped on fault.
 * The VMA covers the whole growable window so /proc/PID/maps shows the
 * pages that are not faulted in yet.
 */
KStatus map_user_stack(AddrSpace& as, size_t pages = USER_STACK_INIT_PAGES) {
  if (pages == 0 || pages > USER_STACK_MAX / PAGE_SIZE) {
    return kerr(KError::Inval);
  }
  uintptr_t mapped = USER_STACK_TOP - PAGE_SIZE * pages;
  if (auto st = as.map_anon(mapped, PAGE_SIZE * pages, VMM_PAGE_RW_EL0); !st) {
    return st;
  }
  if (auto st = as.note_vma(USER_STACK_LIMIT, USER_STACK_TOP, VMM_PAGE_RW_EL0,
                            false);
      !st) {
    as.unmap_range(mapped, PAGE_SIZE * pages);
    as.forget_vma(USER_STACK_LIMIT, USER_STACK_TOP);
    return st;
  }
  return kok();
}

/* Per-string ceiling (Linux MAX_ARG_STRLEN). Combined argv+env budget is
 * ARG_MAX-shaped: a quarter of the 8 MiB main stack → 2 MiB. */
constexpr size_t k_exec_max_str = 128u * 1024u;
constexpr size_t k_exec_arg_max = 2u * 1024u * 1024u;

KStatus copy_user_strvec(uintptr_t uaddr, size_t* budget,
                         std::vector<std::string>* out) {
  out->clear();
  if (uaddr == 0) {
    return kok();
  }
  char* buf = new (std::nothrow) char[k_exec_max_str];
  if (buf == nullptr) {
    return kerr(KError::Nomem);
  }
  for (size_t i = 0;; i++) {
    uintptr_t p = 0;
    if (!UAccess::copyin(&p, uaddr + i * sizeof(uintptr_t), sizeof(p))) {
      delete[] buf;
      return kerr(KError::Fault);
    }
    if (p == 0) {
      delete[] buf;
      return kok();
    }
    if (!UAccess::copyinstr(buf, p, k_exec_max_str)) {
      delete[] buf;
      return kerr(KError::Fault);
    }
    size_t n = strlen(buf) + 1u;
    if (budget != nullptr) {
      if (n > *budget) {
        delete[] buf;
        return kerr(KError::Nomem);
      }
      *budget -= n;
    }
    out->emplace_back(buf);
  }
}

/* Aux vector values filled by the INTERP load path (0 = omit / default). */
struct ExecAuxv {
  bool enabled = false;
  uintptr_t at_phdr = 0;
  uint64_t at_phent = sizeof(Elf64_Phdr);
  uint64_t at_phnum = 0;
  uintptr_t at_base = 0;
  uintptr_t at_entry = 0;
  const char* execfn = nullptr;
};

/*
 * Build Linux-style argc/argv/envp[/auxv] on |proc|'s user stack.
 * Copies via UAccess::copyout_process (PA→KVA); does not switch TTBR0.
 * Returns the new SP (points at argc).
 */
KResult<uintptr_t> write_exec_stack(Process* proc,
                                    const std::vector<std::string>& argv,
                                    const std::vector<std::string>& envp,
                                    const ExecAuxv* auxv = nullptr) {
  if (proc == nullptr) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  size_t str_bytes = 0;
  for (const auto& s : argv) {
    str_bytes += s.size() + 1;
  }
  for (const auto& s : envp) {
    str_bytes += s.size() + 1;
  }
  if (auxv != nullptr && auxv->enabled && auxv->execfn != nullptr) {
    str_bytes += strlen(auxv->execfn) + 1;
  }
  if (auxv != nullptr && auxv->enabled) {
    str_bytes += 16; /* AT_RANDOM */
  }
  /* argc + argv + NULL + envp + NULL + auxv (PAGESZ + SYSINFO + … + NULL) */
  size_t ptr_words = 1 + argv.size() + 1 + envp.size() + 1;
  if (auxv != nullptr && auxv->enabled) {
    ptr_words += 2u * 18u; /* Linux auxv pairs including AT_SYSINFO + AT_NULL */
  } else {
    ptr_words += 2u * 3u; /* AT_PAGESZ + AT_SYSINFO_EHDR + AT_NULL */
  }
  size_t ptr_bytes = ptr_words * sizeof(uint64_t);
  size_t str_aligned = (str_bytes + 15u) & ~static_cast<size_t>(15u);
  size_t total = str_aligned + ptr_bytes;
  total = (total + 15u) & ~static_cast<size_t>(15u);

  size_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
  if (pages == 0) {
    pages = 1;
  }
  if (pages > USER_STACK_MAX / PAGE_SIZE) {
    return kerr_t<uintptr_t>(KError::Nomem);
  }

  /* Stack pages must already be mapped by the caller for |pages|. */
  uintptr_t sp = USER_STACK_TOP - total;
  uintptr_t str_cur = USER_STACK_TOP;
  std::vector<uintptr_t> argv_addrs;
  std::vector<uintptr_t> env_addrs;
  argv_addrs.reserve(argv.size());
  env_addrs.reserve(envp.size());

  for (const auto& s : argv) {
    size_t n = s.size() + 1;
    str_cur -= n;
    if (!UAccess::copyout_process(proc, str_cur, s.c_str(), n)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    argv_addrs.push_back(str_cur);
  }
  for (const auto& s : envp) {
    size_t n = s.size() + 1;
    str_cur -= n;
    if (!UAccess::copyout_process(proc, str_cur, s.c_str(), n)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    env_addrs.push_back(str_cur);
  }

  uintptr_t execfn_addr = 0;
  uintptr_t random_addr = 0;
  if (auxv != nullptr && auxv->enabled) {
    if (auxv->execfn != nullptr) {
      size_t n = strlen(auxv->execfn) + 1;
      str_cur -= n;
      if (!UAccess::copyout_process(proc, str_cur, auxv->execfn, n)) {
        return kerr_t<uintptr_t>(KError::Fault);
      }
      execfn_addr = str_cur;
    }
    str_cur -= 16;
    uint8_t rnd[16];
    Random::fill(rnd, sizeof(rnd));
    if (!UAccess::copyout_process(proc, str_cur, rnd, sizeof(rnd))) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    random_addr = str_cur;
  }

  uintptr_t p = sp;
  uint64_t argc = static_cast<uint64_t>(argv.size());
  if (!UAccess::copyout_process(proc, p, &argc, sizeof(argc))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  p += sizeof(argc);
  for (uintptr_t a : argv_addrs) {
    if (!UAccess::copyout_process(proc, p, &a, sizeof(a))) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    p += sizeof(a);
  }
  uint64_t z = 0;
  if (!UAccess::copyout_process(proc, p, &z, sizeof(z))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  p += sizeof(z);
  for (uintptr_t a : env_addrs) {
    if (!UAccess::copyout_process(proc, p, &a, sizeof(a))) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    p += sizeof(a);
  }
  if (!UAccess::copyout_process(proc, p, &z, sizeof(z))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  p += sizeof(z);

  proc->auxv_.clear();
  auto put_aux = [&](uint64_t key, uint64_t val) -> bool {
    proc->auxv_.push_back(key);
    proc->auxv_.push_back(val);
    if (!UAccess::copyout_process(proc, p, &key, sizeof(key))) {
      return false;
    }
    p += sizeof(key);
    if (!UAccess::copyout_process(proc, p, &val, sizeof(val))) {
      return false;
    }
    p += sizeof(val);
    return true;
  };

  if (auxv != nullptr && auxv->enabled) {
    uint64_t uid = Ns::map_uid_out(proc, proc->uid());
    uint64_t euid = Ns::map_uid_out(proc, proc->euid());
    uint64_t gid = Ns::map_gid_out(proc, proc->gid());
    uint64_t egid = Ns::map_gid_out(proc, proc->egid());
    uint64_t secure = proc->uid() != proc->euid() || proc->gid() != proc->egid();
    if (!put_aux(AT_PHDR, auxv->at_phdr) ||
        !put_aux(AT_PHENT, auxv->at_phent) ||
        !put_aux(AT_PHNUM, auxv->at_phnum) ||
        !put_aux(AT_PAGESZ, PAGE_SIZE) || !put_aux(AT_BASE, auxv->at_base) ||
        !put_aux(AT_FLAGS, 0) || !put_aux(AT_ENTRY, auxv->at_entry) ||
        !put_aux(AT_UID, uid) || !put_aux(AT_EUID, euid) ||
        !put_aux(AT_GID, gid) || !put_aux(AT_EGID, egid) ||
        !put_aux(AT_HWCAP, 0) || !put_aux(AT_CLKTCK, 100) ||
        !put_aux(AT_SECURE, secure) || !put_aux(AT_RANDOM, random_addr) ||
        !put_aux(AT_EXECFN, execfn_addr) ||
        !put_aux(AT_SYSINFO_EHDR, USER_VDSO_BASE) || !put_aux(AT_NULL, 0)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
  } else {
    /* Always publish the vDSO and terminate with AT_NULL for getauxval. */
    if (!put_aux(AT_PAGESZ, PAGE_SIZE) ||
        !put_aux(AT_SYSINFO_EHDR, USER_VDSO_BASE) || !put_aux(AT_NULL, 0)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
  }
  return sp;
}

void set_proc_name(Process* p, const char* path) {
  if (p == nullptr) {
    return;
  }
  const char* base = path;
  if (path != nullptr) {
    for (const char* s = path; *s != '\0'; s++) {
      if (*s == '/') {
        base = s + 1;
      }
    }
  }
  if (base == nullptr || base[0] == '\0') {
    base = "user";
  }
  size_t n = 0;
  while (n + 1 < sizeof(p->name) && base[n] != '\0') {
    p->name[n] = base[n];
    n++;
  }
  p->name[n] = '\0';
}

size_t exec_stack_pages(const std::vector<std::string>& argv,
                        const std::vector<std::string>& envp,
                        bool with_auxv = false, size_t execfn_len = 0) {
  size_t str_bytes = 0;
  for (const auto& s : argv) {
    str_bytes += s.size() + 1;
  }
  for (const auto& s : envp) {
    str_bytes += s.size() + 1;
  }
  if (with_auxv) {
    str_bytes += execfn_len + 1 + 16;
  }
  size_t ptr_words = 1 + argv.size() + 1 + envp.size() + 1;
  if (with_auxv) {
    ptr_words += 2u * 18u; /* Linux auxv pairs including AT_SYSINFO + AT_NULL */
  } else {
    ptr_words += 2u * 3u; /* AT_PAGESZ + AT_SYSINFO_EHDR + AT_NULL */
  }
  size_t ptr_bytes = ptr_words * sizeof(uint64_t);
  size_t total = ((str_bytes + 15u) & ~static_cast<size_t>(15u)) + ptr_bytes;
  total = (total + 15u) & ~static_cast<size_t>(15u);
  size_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
  return pages == 0 ? 1 : pages;
}

void set_dyn_origin(DynObject* obj, const char* path);

/*
 * Map main PT_LOAD, map interpreter ET_DYN (unrelocated), copy phdrs for
 * AT_PHDR. Caller jumps to |entry| (interpreter). Does not run DynLoad.
 */
struct InterpLoadResult {
  uintptr_t entry = 0;
  ExecAuxv aux{};
};

/* Linux AArch64 executables request the glibc loader; DaveOS serves the
 * same PT_INTERP role with /lib/ld-daveos.so. */
bool linux_interpreter(const char* interp) {
  return interp != nullptr &&
         (strcmp(interp, "/lib/ld-linux-aarch64.so.1") == 0 ||
          strcmp(interp, "/lib64/ld-linux-aarch64.so.1") == 0);
}

/* The interpreter is the file on the root filesystem (/lib/ld-daveos.so). */
KResult<DynObject*> load_interpreter(Process* p, const char* interp) {
  const char* path = linux_interpreter(interp) ? "/lib/ld-daveos.so" : interp;
  return DynLoad::load_path(p, path, 0, /*interpreter=*/true);
}

uintptr_t pie_span_from_image(std::span<const uint8_t> image) {
  if (image.size() < sizeof(Elf64_Ehdr)) {
    return 0;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return 0;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff + ph_bytes > image.size()) {
    return 0;
  }
  const auto* ph =
      reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  uintptr_t min_va = UINTPTR_MAX;
  uintptr_t max_va = 0;
  bool any = false;
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t lo = static_cast<uintptr_t>(ph[i].p_vaddr);
    uintptr_t hi = lo + static_cast<uintptr_t>(ph[i].p_memsz);
    if (!any || lo < min_va) {
      min_va = lo;
    }
    if (!any || hi > max_va) {
      max_va = hi;
    }
    any = true;
  }
  if (!any) {
    return 0;
  }
  uintptr_t page_lo = min_va & ~(uintptr_t{PAGE_SIZE} - 1u);
  uintptr_t page_hi = (max_va + PAGE_SIZE - 1u) & ~(uintptr_t{PAGE_SIZE} - 1u);
  return page_hi - page_lo;
}

/* Linux AT_PHDR is the mapped address of the executable's program headers. */
uintptr_t mapped_at_phdr(std::span<const uint8_t> image, uintptr_t bias) {
  if (image.size() < sizeof(Elf64_Ehdr)) {
    return 0;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return 0;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff > image.size() || eh->e_phoff + ph_bytes > image.size()) {
    return 0;
  }
  const auto* ph =
      reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_PHDR && ph[i].p_vaddr != 0) {
      return bias + static_cast<uintptr_t>(ph[i].p_vaddr);
    }
  }
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_filesz == 0) {
      continue;
    }
    if (eh->e_phoff >= ph[i].p_offset &&
        eh->e_phoff + ph_bytes <= ph[i].p_offset + ph[i].p_filesz) {
      return bias + static_cast<uintptr_t>(ph[i].p_vaddr) +
             static_cast<uintptr_t>(eh->e_phoff - ph[i].p_offset);
    }
  }
  return 0;
}

uintptr_t pie_load_base(AddrSpace& as, std::span<const uint8_t> image) {
  uintptr_t span = pie_span_from_image(image);
  if (span == 0) {
    return 0;
  }
  if (USER_CODE_BASE + span <= USER_SIGTRAMP_BASE) {
    return USER_CODE_BASE;
  }
  /* Large PIEs cannot sit in the 128 MiB window below the fixed helper
   * pages. Park them in a hole above the mmap bump. */
  constexpr uintptr_t kLargePieBase = UINT64_C(0xb0000000);
  return as.find_hole(kLargePieBase, USER_STACK_LIMIT, span);
}

KResult<InterpLoadResult> load_with_interpreter(
    Process* p, std::span<const uint8_t> image, const char* interp,
    const char* execfn, std::unique_ptr<uint8_t[]> owned = {},
    bool segments_mapped = false, uintptr_t pie_bias = 0) {
  InterpLoadResult out{};
  if (p == nullptr || interp == nullptr || interp[0] == '\0') {
    return kerr_t<InterpLoadResult>(KError::Inval);
  }
  ElfLoader elf(image);
  /*
   * ET_DYN is a PIE. Its virtual addresses start near zero, so ElfLoader
   * rejects the entry. Map it at the fixed USER_CODE_BASE; ld-daveos adds
   * that same bias. ET_EXEC stays at its link addresses.
   */
  const bool pie = image.size() >= sizeof(Elf64_Ehdr) &&
                   reinterpret_cast<const Elf64_Ehdr*>(image.data())->e_type ==
                       3;
  uintptr_t main_entry = 0;
  if (pie) {
    uintptr_t bias = pie_bias != 0 ? pie_bias : USER_CODE_BASE;
    KResult<DynObject*> main_obj =
        segments_mapped
            ? DynLoad::register_mapped_main(p, image, execfn, &owned, bias)
            : DynLoad::load_image(p, image, execfn, bias, std::move(owned));
    if (!main_obj) {
      return kerr_t<InterpLoadResult>(main_obj.error());
    }
    set_dyn_origin(*main_obj, execfn);
    if (!segments_mapped) {
      DynLoad::link(p, *main_obj);
    }
    main_entry = DynLoad::entry(*main_obj);
  } else {
    if (!elf.valid()) {
      return kerr_t<InterpLoadResult>(KError::Inval);
    }
    if (!segments_mapped) {
      if (auto st = elf.load_into(p->as); !st) {
        return kerr_t<InterpLoadResult>(st.error());
      }
    }
    /*
     * Publish the main on the DynLoad link map (symbol lookup only) so that
     * when ld-daveos dlopen()s libcdaveos.so, CRT symbols living in the main
     * (errno/malloc/…) resolve. Userland ld relocates the main GOT later.
     * Prefer stealing |owned| so large AdAstra images are not double-copied
     * on the fixed kernel heap.
     */
    /*
     * Compact streamed ET_EXEC keeps only ehdr+phdrs in |image|, so
     * image_has_dynamic is false even though PT_DYNAMIC is listed and the
     * segments are already mapped. Publish the main for on-demand
     * dlsym(RTLD_DEFAULT) lookups in the user mapping.
     */
    if (DynLoad::image_has_dynamic(image) ||
        (segments_mapped && DynLoad::image_lists_dynamic(image))) {
      auto main_obj = DynLoad::register_mapped_main(
          p, image, execfn, owned ? &owned : nullptr);
      if (main_obj) {
        set_dyn_origin(*main_obj, execfn);
      } else if (DynLoad::image_has_dynamic(image)) {
        return kerr_t<InterpLoadResult>(main_obj.error());
      }
    }
    main_entry = elf.entry();
  }

  const void* phdrs = nullptr;
  uint16_t phnum = 0;
  uint16_t phentsize = 0;
  if (!elf.phdrs(&phdrs, &phnum, &phentsize) || phdrs == nullptr ||
      phnum == 0) {
    return kerr_t<InterpLoadResult>(KError::Inval);
  }
  size_t ph_bytes = static_cast<size_t>(phnum) * static_cast<size_t>(phentsize);
  if (ph_bytes > PAGE_SIZE) {
    return kerr_t<InterpLoadResult>(KError::Inval);
  }
  /* RW so kernel copyout can fill AT_PHDR; contents are not mutated later. */
  if (auto st = p->as.map_anon(USER_AUX_PHDR_BASE, PAGE_SIZE, VMM_PAGE_RW_EL0);
      !st) {
    return kerr_t<InterpLoadResult>(st.error());
  }
  if (!UAccess::copyout_process(p, USER_AUX_PHDR_BASE, phdrs, ph_bytes)) {
    return kerr_t<InterpLoadResult>(KError::Fault);
  }

  /* Map interpreter only — userland ld.so relocates itself and the main. */
  auto interp_obj = load_interpreter(p, interp);
  if (!interp_obj) {
    return kerr_t<InterpLoadResult>(interp_obj.error());
  }
  uintptr_t interp_entry = DynLoad::entry(*interp_obj);
  uintptr_t interp_base = (*interp_obj)->load_bias;
  /* Keep dlopen bump allocator above a fixed-address interpreter. */
  if ((*interp_obj)->map_end > p->dso_next) {
    p->dso_next = (*interp_obj)->map_end;
  }
  /*
   * Fixed-address ld-daveos is linked at USER_DSO_BASE with load_bias 0.
   * AT_BASE must still be the interpreter's load address so userland ld
   * can size the DSO bump window from its PHDRs.
   */
  if (interp_base == 0 && interp_entry >= USER_DSO_BASE &&
      interp_entry < USER_STACK_LIMIT) {
    interp_base = USER_DSO_BASE;
  }
  /* Drop kernel bookkeeping; PT_LOAD pages stay in the address space. */
  DynLoad::destroy(*interp_obj);

  if (interp_entry < USER_VA_MIN) {
    return kerr_t<InterpLoadResult>(KError::Inval);
  }

  out.entry = interp_entry;
  out.aux.enabled = true;
  uintptr_t phdr_bias = 0;
  if (pie) {
    phdr_bias = pie_bias != 0 ? pie_bias : USER_CODE_BASE;
  }
  uintptr_t mapped_phdr = mapped_at_phdr(image, phdr_bias);
  out.aux.at_phdr = mapped_phdr != 0 ? mapped_phdr : USER_AUX_PHDR_BASE;
  out.aux.at_phent = phentsize;
  out.aux.at_phnum = phnum;
  out.aux.at_base = interp_base;
  out.aux.at_entry = main_entry;
  out.aux.execfn = execfn != nullptr ? execfn : "";
  return out;
}

/* Publish full Linux auxv (AT_PHDR, AT_RANDOM, etc.) for static ELFs too. */
KStatus populate_static_auxv(Process* p, const ElfLoader& elf,
                             const char* execfn, ExecAuxv* out) {
  if (p == nullptr || out == nullptr) {
    return kerr(KError::Inval);
  }
  const void* phdrs = nullptr;
  uint16_t phnum = 0;
  uint16_t phentsize = 0;
  if (!elf.phdrs(&phdrs, &phnum, &phentsize) || phdrs == nullptr ||
      phnum == 0) {
    return kok();
  }
  size_t ph_bytes = static_cast<size_t>(phnum) * static_cast<size_t>(phentsize);
  if (ph_bytes > PAGE_SIZE) {
    return kok();
  }
  if (auto st = p->as.map_anon(USER_AUX_PHDR_BASE, PAGE_SIZE, VMM_PAGE_RW_EL0);
      !st) {
    return st;
  }
  if (!UAccess::copyout_process(p, USER_AUX_PHDR_BASE, phdrs, ph_bytes)) {
    return kerr(KError::Fault);
  }
  out->enabled = true;
  uintptr_t mapped_phdr = 0;
  const auto* ph = static_cast<const Elf64_Phdr*>(phdrs);
  for (uint16_t i = 0; i < phnum; i++) {
    if (ph[i].p_type == PT_PHDR && ph[i].p_vaddr != 0) {
      mapped_phdr = static_cast<uintptr_t>(ph[i].p_vaddr);
      break;
    }
  }
  out->at_phdr = mapped_phdr != 0 ? mapped_phdr : USER_AUX_PHDR_BASE;
  out->at_phent = phentsize;
  out->at_phnum = phnum;
  out->at_base = 0;
  out->at_entry = elf.entry();
  out->execfn = execfn != nullptr ? execfn : "";
  return kok();
}

/* vDSO (incl. rt_sigreturn) + uthread trampoline. */
KStatus map_user_helpers(AddrSpace& as) {
  if (auto st = vdso_map(as); !st) {
    return st;
  }
  return UThread::map_tramp(as);
}

void proc_free_dyn_objects(Process* p) {
  if (p == nullptr) {
    return;
  }
  DynLoad::clear_link_map(p);
  p->dso_next = 0;
}

/*
 * Map |image| (has PT_DYNAMIC) into |p|->as, load DT_NEEDED, relocate.
 * |p|->as must already be empty/created; dyn_objects should be cleared.
 * Returns the relocated entry PC.
 */
void set_dyn_origin(DynObject* obj, const char* path) {
  if (obj == nullptr || path == nullptr) {
    return;
  }
  const char* slash = nullptr;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      slash = s;
    }
  }
  if (slash == nullptr) {
    /* Embedded create_elf image: treat as /bin/<name> for $ORIGIN. */
    snprintf(obj->origin_dir, sizeof(obj->origin_dir), "/bin");
    return;
  }
  size_t n = static_cast<size_t>(slash - path);
  if (n == 0) {
    obj->origin_dir[0] = '/';
    obj->origin_dir[1] = '\0';
    return;
  }
  if (n >= sizeof(obj->origin_dir)) {
    n = sizeof(obj->origin_dir) - 1;
  }
  memcpy(obj->origin_dir, path, n);
  obj->origin_dir[n] = '\0';
}

KResult<uintptr_t> load_dynamic_main(Process* p, std::span<const uint8_t> image,
                                     const char* name, const char* origin_path) {
  if (p == nullptr || !DynLoad::image_has_dynamic(image)) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  auto main_obj = DynLoad::load_image(p, image, name, 0);
  if (!main_obj) {
    return kerr_t<uintptr_t>(main_obj.error());
  }
  set_dyn_origin(*main_obj, origin_path != nullptr ? origin_path : name);
  DynLoad::link(p, *main_obj);
  if (auto st = DynLoad::load_needed_and_relocate(p, *main_obj); !st) {
    return kerr_t<uintptr_t>(st.error());
  }
  if (auto st = DynLoad::run_init(p, *main_obj); !st) {
    return kerr_t<uintptr_t>(st.error());
  }
  uintptr_t entry = DynLoad::entry(*main_obj);
  if (entry < USER_VA_MIN) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  return entry;
}

void proc_free_thread_resources(Process* p) {
  if (p == nullptr) {
    return;
  }
  Thread* t = p->threads;
  p->threads = nullptr;
  p->thread = nullptr;
  p->live_threads = 0;
  while (t != nullptr) {
    Thread* next = t->proc_next;
    t->proc_next = nullptr;
    Ptrace::thread_exit(t, p->exit_status);
    t->uflags |= THREAD_UF_EXIT_REQ;
    (void)thread_cancel_io(*t);
    UThread::free_user_resources(t);
    thread_release_kstack(t);
    Mutex::release_thread(t);
    if (t == scheduler.current) {
      t->proc = nullptr;
      t->sp = nullptr;
      t->state = THREAD_UNUSED;
    } else if (t->on_cpu != 0) {
      /* restore_and_eret still has to clear on_cpu on this TCB. */
      t->state = THREAD_DEAD;
      t->proc = nullptr;
    } else {
      scheduler.free_thread(*t);
    }
    t = next;
  }
}

void proc_reap(Process* p, int* status_out) {
  if (status_out != nullptr) {
    *status_out = p->exit_status;
  }
  if (p == init_reaper) {
    init_reaper = nullptr;
  }
  children_remove(p->parent, p);
  p->parent = nullptr;
  proc_free_thread_resources(p);
  proc_free_dyn_objects(p);
  FileLock::drop_process(p);
  p->fds.clear();
  sysvipc_on_exit(p);
  Ns::drop(p);
  PidFd::detach_all(p);
  SignalFd::detach_owner(p);
  /* Releases the table's KRefPtr<Process>; ~Process() destroys p->as once
   * the last holder (e.g. an in-flight AIO job) drops its reference. */
  proc_table_remove(p);
}

/*
 * Called as parent exits. Like Unix, live children are reparented to init so
 * init can wait for them. Zombie children are handed to init too (SIGCHLD and
 * a wake, so init reaps them). With no init, children have no parent: zombies
 * are reaped now and live ones are reaped when they exit.
 */
void proc_orphan_children(Process* parent) {
  Ptrace::detach_all(parent);
  /*
   * Adopter: the nearest live ancestor that set PR_SET_CHILD_SUBREAPER, else
   * init. Computed before clearing init so an exiting init is never chosen.
   */
  Process* adopter = nullptr;
  for (Process* a = parent->parent; a != nullptr; a = a->parent) {
    const uint32_t pid = Ns::pid_in(a, parent->ns_.pid.get());
    if (pid == 0) break;
    if ((a->child_subreaper_ || (pid == 1 && parent->ns_.pid->level() > 0)) &&
        (a->state == PROC_LIVE || a->state == PROC_STOPPED)) {
      adopter = a;
      break;
    }
  }
  if (adopter == nullptr && parent != init_reaper) {
    adopter = init_reaper;
  }
  if (parent == init_reaper) {
    init_reaper = nullptr;
  }
  bool zombie_adopted = false;
  Process* p = parent->children;
  parent->children = nullptr;
  while (p != nullptr) {
    Process* next = p->sibling;
    p->sibling = nullptr;
    p->vfork_waiter_tid_ = 0;
    if (adopter != nullptr) {
      p->parent = adopter;
      children_insert(adopter, p);
      if (p->state == PROC_ZOMBIE) {
        zombie_adopted = true;
        /* May reap p now if init is already waiting; next is saved above. */
        proc_wake_waiter(p);
      }
    } else {
      p->parent = nullptr;
      if (p->state == PROC_ZOMBIE) {
        proc_reap(p, nullptr);
      }
    }
    p = next;
  }
  if (zombie_adopted) {
    (void)Process::kill(adopter->id, DAVEOS_SIGCHLD);
  }
}

int has_live_child(Process* parent) {
  for (Process* p = parent->children; p != nullptr; p = p->sibling) {
    if (p->state == PROC_LIVE) {
      return 1;
    }
  }
  return 0;
}

TrapFrame* user_init_frame(void* kstack, uint32_t kstack_size, uintptr_t entry,
                           uint64_t arg) {
  uintptr_t top =
      (reinterpret_cast<uintptr_t>(kstack) + kstack_size) & ~(uintptr_t)0xf;
  TrapFrame* f = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memset(f, 0, sizeof(*f));
  f->x[0] = arg;
  f->elr = entry;
  trap_init_user(f); /* EL0t, IRQs enabled */
  return f;
}

/* Linux RT 1..99 maps onto 31..21, below kernel threads and above OTHER. */
static uint8_t rt_queue_prio(unsigned rt) {
  if (rt < 1) {
    rt = 1;
  }
  if (rt > 99) {
    rt = 99;
  }
  return static_cast<uint8_t>(31u - ((rt - 1u) * 10u) / 98u);
}

static uint8_t user_base_prio(const Thread* t) {
  uint32_t pol = t->sched_policy & ~SCHED_RESET_ON_FORK;
  if (pol == SCHED_FIFO || pol == SCHED_RR) {
    return rt_queue_prio(t->rt_prio);
  }
  return static_cast<uint8_t>(PROC_USER_PRIO);
}

static void assign_user_sched(Thread* t, const Thread* parent) {
  if (parent != nullptr) {
    if (parent->sched_policy & SCHED_RESET_ON_FORK) {
      // Reset RT policy and negative nice, never boost a niced fair child.
      if ((parent->sched_policy & ~SCHED_RESET_ON_FORK) == SCHED_OTHER &&
          parent->sched_nice > 0) {
        t->sched_nice = parent->sched_nice;
      }
    } else {
      t->sched_policy = parent->sched_policy;
      t->rt_prio = parent->rt_prio;
      t->sched_nice = parent->sched_nice;
    }
  }
  t->base_priority = user_base_prio(t);
  t->priority = t->base_priority;
  t->slice_left = sched_slice(t);
}

int proc_attach_thread(Process* p, TrapFrame* frame, uint64_t user_sp) {
  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    return -1;
  }

  void* kstack = nullptr;
  if (frame == nullptr) {
    kstack = thread_alloc_kstack();
    if (kstack == nullptr) {
      scheduler.free_thread(*t);
      return -1;
    }
    frame = user_init_frame(kstack, THREAD_KSTACK_SIZE, p->entry, 0);
  }

  uintptr_t tls_base = 0;
  size_t tls_size = 0;
  uint64_t tp = 0;
  if (auto st = UThread::alloc_tls(p, &tls_base, &tls_size, &tp); !st) {
    if (kstack != nullptr) {
      thread_free_kstack(kstack);
    }
    scheduler.free_thread(*t);
    return -1;
  }

  t->name = "user";
  assign_user_sched(t, nullptr);
  t->user_sp = user_sp;
  t->stack_low = USER_STACK_LIMIT;
  t->stack_bytes = USER_STACK_MAX;
  t->stack_guard = 0;
  t->kstack = kstack;
  t->kstack_size = kstack != nullptr ? THREAD_KSTACK_SIZE : 0;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->sp = frame;
  t->tls_base = tls_base;
  t->tls_size = tls_size;
  t->user_tls = tp;
  UThread::link(p, t, true);
  scheduler.make_ready(*t);
  return 0;
}

void wake_one_waiter(Process* waiter_proc, Process* zombie, bool reap) {
  int status = 0;
  uint32_t pid = 0;
  uintptr_t uaddr = 0;
  uintptr_t infop = 0;
  Thread* waiter = nullptr;
  {
    IrqSave lock;
    if (waiter_proc == nullptr || waiter_proc->wait_thread == nullptr) {
      return;
    }
    if (waiter_proc->wait_pid != 0 && waiter_proc->wait_pid != zombie->id) {
      return;
    }

    status = zombie->exit_status;
    pid = Ns::pid_in(zombie, waiter_proc->ns_.pid.get());
    uaddr = waiter_proc->wait_status_uaddr;
    infop = waiter_proc->wait_infop_uaddr;
    waiter = waiter_proc->wait_thread;
    waiter_proc->wait_thread = nullptr;
    waiter_proc->wait_status_uaddr = 0;
    waiter_proc->wait_infop_uaddr = 0;
    waiter_proc->wait_pid = 0;
    waiter_proc->wait_options = 0;
  }

  if (reap) {
    proc_reap(zombie, nullptr);
  } else {
    /* Tracer observed exit; parent still reaps later. */
    zombie->tracer_ = nullptr;
  }

  if (uaddr != 0 || infop != 0) {
    Process* saved = Process::current;
    Process::current = waiter_proc;
    if (waiter_proc->as.root != nullptr) {
      waiter_proc->as.activate();
    }
    if (uaddr != 0) {
      (void)UAccess::copyout(uaddr, &status, sizeof(status));
    }
    if (infop != 0) {
      DaveosSiginfo info{};
      info.si_signo = DAVEOS_SIGCHLD;
      info.si_pid = static_cast<int32_t>(pid);
      if (daveos_wait_signaled(status)) {
        info.si_code = DAVEOS_CLD_KILLED;
        info.si_status = daveos_wait_term_sig(status);
      } else {
        info.si_code = DAVEOS_CLD_EXITED;
        info.si_status = daveos_wait_exit_code(status);
      }
      (void)UAccess::copyout(infop, &info, sizeof(info));
    }
    Process::current = saved;
    if (saved != nullptr && saved->as.root != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }

  thread_complete_io(*waiter, infop != 0 ? int64_t{0}
                                        : static_cast<int64_t>(pid));
  scheduler.wake(*waiter);
}

void proc_wake_waiter(Process* zombie) {
  Process* tracer = zombie->tracer_;
  Process* parent = zombie->parent;
  /* Prefer waking a tracer waiting on this pid (non-parent attach). */
  if (tracer != nullptr && tracer != parent && tracer->wait_thread != nullptr) {
    if (tracer->wait_pid == 0 || tracer->wait_pid == zombie->id) {
      wake_one_waiter(tracer, zombie, false);
      /* Fall through: parent may also be waiting to reap. */
    }
  }
  if (parent == nullptr || parent->wait_thread == nullptr) {
    return;
  }
  if (parent->wait_pid != 0 && parent->wait_pid != zombie->id) {
    return;
  }
  const bool reap = (parent->wait_options & DAVEOS_WNOWAIT) == 0;
  wake_one_waiter(parent, zombie, reap);
}

}  // namespace

void Process::note_image_name(const char* name) {
  set_proc_name(this, name != nullptr && name[0] != '\0' ? name : "user");
  cmdline_.clear();
  environ_.clear();
  cmdline_.assign(this->name);
  cmdline_.push_back('\0');
}

void Process::init() {
  current = nullptr;
  proc_table = new ProcTable();
  proc_table->reserve(PROC_MAX_DEFAULT);
}

Process* Process::create_elf(const void* elf_image, size_t elf_len,
                             bool attach_console) {
  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return nullptr;
  }
  /* Releases the id if this function returns before the process is published. */
  PidHold pid_hold(id);

  auto owned = std::unique_ptr<Process>(new (std::nothrow) Process{});
  if (!owned) {
    return nullptr;
  }
  Process* p = owned.get();
  p->id = id;
  p->state = PROC_LIVE;
  p->mm_ = new (std::nothrow) Memory(p);
  if (!p->mm_) return nullptr;
  p->init_rlimits();
  if (kSafetyBuild) {
    syscall_allow_unix(&p->syscall_allow);
  }
  set_proc_name(p, "user");

  if (!p->as.create()) {
    return nullptr;
  }

  std::span<const uint8_t> image{static_cast<const uint8_t*>(elf_image),
                                 elf_len};
  uintptr_t entry_pc = 0;
  ElfLoader elf(image);
  ExecAuxv aux{};
  char interp[128];
  const bool has_interp = elf.interp_path(interp, sizeof(interp));
  p->linux_abi = has_interp && linux_interpreter(interp);

  /* Fds/cwd needed so load_path can resolve /lib/ld-daveos.so. */
  if (attach_console) {
    if (!p->fds.init_stdio()) {
      p->as.destroy();
      return nullptr;
    }
  } else if (!p->fds.init_cwd_only()) {
    p->as.destroy();
    return nullptr;
  }

  if (has_interp) {
    auto loaded = load_with_interpreter(p, image, interp, "main");
    if (!loaded) {
      proc_free_dyn_objects(p);
      p->as.destroy();
      return nullptr;
    }
    entry_pc = loaded->entry;
    aux = loaded->aux;
  } else if (DynLoad::image_has_dynamic(image)) {
    auto dyn = load_dynamic_main(p, image, "main", nullptr);
    if (!dyn) {
      proc_free_dyn_objects(p);
      p->as.destroy();
      return nullptr;
    }
    entry_pc = *dyn;
  } else if (!elf.valid() || !elf.load_into(p->as)) {
    p->as.destroy();
    return nullptr;
  } else {
    entry_pc = elf.entry();
    if (!populate_static_auxv(p, elf, "main", &aux)) {
      p->as.destroy();
      return nullptr;
    }
  }

  size_t stack_pages =
      exec_stack_pages({}, {}, aux.enabled, aux.execfn != nullptr
                                                 ? strlen(aux.execfn)
                                                 : 0);
  if (stack_pages < USER_STACK_INIT_PAGES) {
    stack_pages = USER_STACK_INIT_PAGES;
  }
  if (!map_user_stack(p->as, stack_pages) || !map_user_helpers(p->as)) {
    proc_free_dyn_objects(p);
    p->as.destroy();
    return nullptr;
  }

  auto tls = elf.tls_info();
  /* Dynamic mains may fail ElfLoader::valid (PIE entry); read TLS via phdrs. */
  if (tls.memsz == 0 && DynLoad::image_has_dynamic(image)) {
    /* Fall through: no PT_TLS is fine for many demos. */
  }
  p->tls_memsz = tls.memsz;
  p->tls_filesz = tls.filesz;
  p->tls_align = tls.align;
  p->tls_file_off = tls.file_off;
  p->tls_image = static_cast<const uint8_t*>(elf_image);
  p->tls_image_len = elf_len;

  p->entry = entry_pc;
  p->exit_status = 0;
  p->sid_ = 0;
  p->pgid_ = 0;
  p->ctty_rdev_ = 0;
  /* New processes start as root; login will drop privileges later. */
  p->ruid_ = p->euid_ = p->suid_ = 0;
  p->rgid_ = p->egid_ = p->sgid_ = 0;
  p->ngroups_ = 0;
  p->cap_eff_ = p->cap_perm_ = kCapAllBits;
  p->cap_inh_ = p->cap_amb_ = 0;
  p->secbits_ = 0;

  /* argc=0 / empty argv/env so crt0 can read the stack safely. */
  auto sp = write_exec_stack(p, {}, {}, aux.enabled ? &aux : nullptr);
  if (!sp) {
    proc_free_dyn_objects(p);
    p->as.destroy();
    return nullptr;
  }
  p->stack_top = *sp;

  if (auto st = p->account_new_charge(); !st) {
    proc_free_dyn_objects(p);
    p->as.destroy();
    return nullptr;
  }

  proc_table_insert(std::move(owned));
  if (!CgroupCtl::attach_root(p)) {
    proc_free_dyn_objects(p);
    p->as.destroy();
    proc_table_remove(p);
    return nullptr;
  }
  if (auto st = Ns::attach_initial(p); !st) {
    proc_free_dyn_objects(p);
    p->as.destroy();
    proc_table_remove(p);
    return nullptr;
  }
  return p;
}

Process* Process::create_from_path(const char* path, bool attach_console) {
  if (path == nullptr || path[0] != '/') {
    return nullptr;
  }
  auto vn = vfs.lookup(path, nullptr, true);
  if (!vn || vn->kind() != VnodeKind::Reg || vn->fs() == nullptr ||
      vn->fs_id() == 0) {
    return nullptr;
  }
  DaveWireStatus st{};
  if (auto s = vn->fs()->inode_status(vn->fs_id(), &st); !s) {
    return nullptr;
  }
  if (st.size == 0 || st.size > VFS_DISK_FILE_MAX) {
    return nullptr;
  }
  size_t sz = static_cast<size_t>(st.size);
  std::unique_ptr<uint8_t[]> owned(new (std::nothrow) uint8_t[sz]);
  if (!owned) {
    return nullptr;
  }
  auto n = vn->fs()->read_kernel(vn->fs_id(), 0, owned.get(), sz);
  if (!n || *n != sz) {
    return nullptr;
  }
  Process* p = create_elf(owned.get(), sz, attach_console);
  if (p == nullptr) {
    return nullptr;
  }
  /* create_elf keeps a pointer at the file bytes for the PT_TLS template.
   * Keep only that template so the file buffer can be released. Fork shares
   * the template pointer; it stays for the life of the boot. */
  bool keep_file = false;
  if (p->tls_filesz > 0 && p->tls_image != nullptr &&
      p->tls_file_off + p->tls_filesz <= p->tls_image_len) {
    auto* tmpl = new (std::nothrow) uint8_t[p->tls_filesz];
    if (tmpl == nullptr) {
      keep_file = true;
    } else {
      memcpy(tmpl, p->tls_image + p->tls_file_off, p->tls_filesz);
      p->tls_image = tmpl;
      p->tls_file_off = 0;
      p->tls_image_len = p->tls_filesz;
    }
  } else {
    p->tls_image = nullptr;
    p->tls_image_len = 0;
    p->tls_file_off = 0;
  }
  if (keep_file) {
    owned.release();
  }
  p->exe_path_.assign(path);
  return p;
}

KResult<int64_t> Process::setsid() {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr_t<int64_t>(KError::Inval);
  }
  /* Already a session leader. */
  if (p->sid_ == p->id) {
    return kerr_t<int64_t>(KError::Inval);
  }
  p->sid_ = p->id;
  p->pgid_ = p->id;
  p->ctty_rdev_ = 0;
  return static_cast<int64_t>(Ns::visible_pid(p));
}

void Process::maybe_acquire_ctty(uint32_t rdev, int flags) {
  if (rdev == 0 || rdev == VFS_RDEV_TTY) {
    return;
  }
  if ((flags & VFS_O_NOCTTY) != 0) {
    return;
  }
  if (sid_ != id || ctty_rdev_ != 0) {
    return;
  }
  ctty_rdev_ = rdev;
  if (uint32_t* slot = fg_slot_of(rdev); slot != nullptr) {
    *slot = pgid_;
  }
}

KResult<int64_t> Process::getgroups(uintptr_t list_uaddr, int size) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (size < 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  int n = static_cast<int>(p->ngroups_);
  if (size == 0) {
    return static_cast<int64_t>(n);
  }
  if (list_uaddr == 0) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (size < n) {
    return kerr_t<int64_t>(KError::Inval); /* ERANGE */
  }
  uint32_t groups[k_ngroups_max];
  for (int i = 0; i < n; ++i) groups[i] = Ns::map_gid_out(p, p->groups_[i]);
  if (n > 0 &&
      !UAccess::copyout(list_uaddr, groups,
                        static_cast<size_t>(n) * sizeof(uint32_t))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

namespace {

/* Linux securebits (SECBIT_*) and their lock bits; lock bit = securebit << 1. */
constexpr uint64_t kSecbitNoroot = 1ULL << 0;
constexpr uint64_t kSecbitNoSetuidFixup = 1ULL << 2;
constexpr uint64_t kSecbitKeepCaps = 1ULL << 4;
constexpr uint64_t kSecbitNoCapAmbientRaise = 1ULL << 6;
constexpr uint64_t kSecbitsAll = 0x55;
constexpr uint64_t kSecbitsLocks = 0xaa;

constexpr int kCapSetpcap = 8;
constexpr int kCapSysNice = 23;
constexpr int kCapLastCap = 40;

/* Linux capability ABI versions: v1 has one data word, v2/v3 have two. */
constexpr uint32_t kCapVersion1 = 0x19980330;
constexpr uint32_t kCapVersion2 = 0x20071026;
constexpr uint32_t kCapVersion3 = 0x20080522;

constexpr int kPrSetName = 15;
constexpr int kPrGetSeccomp = 21;
constexpr int kPrSetSeccomp = 22;
constexpr int kPrSetNoNewPrivs = 38;
constexpr int kPrGetNoNewPrivs = 39;
constexpr int kPrGetName = 16;
constexpr int kPrGetDumpable = 3;
constexpr int kPrSetDumpable = 4;
constexpr int kPrSetTimerslack = 29;
constexpr int kPrGetTimerslack = 30;
constexpr uint64_t kDefaultTimerSlackNs = 50000;
constexpr int kPrSetChildSubreaper = 36;
constexpr int kPrGetChildSubreaper = 37;
constexpr int kPrGetSecurebits = 27;
constexpr int kPrSetSecurebits = 28;
constexpr int kPrCapBsetRead = 23;
constexpr int kPrSetVma = 0x53564d41;
constexpr int kPrCapAmbient = 47;
constexpr uint64_t kPrCapAmbientIsSet = 1;
constexpr uint64_t kPrCapAmbientRaise = 2;
constexpr uint64_t kPrCapAmbientLower = 3;
constexpr uint64_t kPrCapAmbientClearAll = 4;

/* sched_getaffinity returns the first 8 bytes (CPUs 0..63). */
constexpr size_t kCpuMaskBytes = 8;
constexpr size_t kCpuSetBytes = 128;

struct CapHeader {
  uint32_t version;
  int32_t pid;
};

struct CapData {
  uint32_t effective;
  uint32_t permitted;
  uint32_t inheritable;
};

/* Live process with |pid|, or null. */
Process* LiveProcess(uint32_t pid) {
  Process* p = Ns::find_visible(pid);
  return (p != nullptr && p->state == PROC_LIVE) ? p : nullptr;
}

bool CapHasBit(uint64_t set, int cap) { return ((set >> cap) & 1) != 0; }

/*
 * Linux cap_emulate_setxuid(): after a uid change, permitted and effective
 * capabilities are dropped when every uid leaves 0 (unless SECBIT_KEEP_CAPS),
 * effective is dropped when the euid leaves 0, and effective follows permitted
 * when the euid becomes 0. SECBIT_NO_SETUID_FIXUP disables this. A change of
 * euid clears the ambient set.
 */
void CapsFollowUidChange(Process* p, uint32_t old_ruid, uint32_t old_euid,
                         uint32_t old_suid) {
  if (p->euid_ != old_euid) {
    p->cap_amb_ = 0;
  }
  if ((p->secbits_ & kSecbitNoSetuidFixup) == 0) {
    auto root = [p](uint32_t uid) { return Ns::map_uid_out(p, uid) == 0; };
    bool old_has_root = root(old_ruid) || root(old_euid) || root(old_suid);
    bool new_has_root = root(p->ruid_) || root(p->euid_) || root(p->suid_);
    if (old_has_root && !new_has_root &&
        (p->secbits_ & kSecbitKeepCaps) == 0) {
      p->cap_perm_ = 0;
      p->cap_eff_ = 0;
    }
    if (root(old_euid) && !root(p->euid_)) {
      p->cap_eff_ = 0;
    }
    if (!root(old_euid) && root(p->euid_)) {
      p->cap_eff_ = p->cap_perm_;
    }
  }
  p->cap_amb_ &= p->cap_perm_ & p->cap_inh_;
}

/*
 * Linux cap_bprm_creds_from_file() with no file capabilities: an exec that
 * leaves euid 0 gives every capability (unless SECBIT_NOROOT), any other exec
 * leaves only the ambient set. A set-id exec clears the ambient set.
 */
void ExecCapabilities(Process* p) {
  bool setid = p->euid_ != p->ruid_ || p->egid_ != p->rgid_;
  if (setid) {
    p->cap_amb_ = 0;
  }
  if (Ns::map_uid_out(p, p->euid_) == 0 && (p->secbits_ & kSecbitNoroot) == 0) {
    p->cap_perm_ = kCapAllBits;
  } else {
    p->cap_perm_ = p->cap_amb_;
  }
  p->cap_eff_ = p->cap_perm_;
  p->cap_amb_ &= p->cap_perm_ & p->cap_inh_;
}

// Process credentials always use kernel IDs. Never compare a user-supplied
// namespace ID directly to a saved kernel credential.
bool map_id(const IdMap& map, uint32_t& id, bool allow_unchanged = false) {
  if (id == UINT32_MAX && allow_unchanged) return true;
  auto host = map.to_host(id);
  if (!host) return false;
  id = *host;
  return true;
}

}  // namespace

KStatus Process::setuid(uint32_t uid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (!map_id(p->ns_.user->uid_map(), uid)) return kerr(KError::Inval);
  uint32_t old_ruid = p->ruid_;
  uint32_t old_euid = p->euid_;
  uint32_t old_suid = p->suid_;
  if (Ns::capable(p->ns_.user.get(), Ns::kCapSetuid)) {
    p->ruid_ = p->euid_ = p->suid_ = uid;
    CapsFollowUidChange(p, old_ruid, old_euid, old_suid);
    return kok();
  }
  if (uid != p->ruid_ && uid != p->suid_) {
    return kerr(KError::Perm);
  }
  p->euid_ = uid;
  CapsFollowUidChange(p, old_ruid, old_euid, old_suid);
  return kok();
}

KStatus Process::seteuid(uint32_t uid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (!map_id(p->ns_.user->uid_map(), uid)) return kerr(KError::Inval);
  if (!Ns::capable(p->ns_.user.get(), Ns::kCapSetuid) &&
      uid != p->ruid_ && uid != p->euid_ && uid != p->suid_) {
    return kerr(KError::Perm);
  }
  uint32_t old_ruid = p->ruid_;
  uint32_t old_euid = p->euid_;
  uint32_t old_suid = p->suid_;
  p->euid_ = uid;
  CapsFollowUidChange(p, old_ruid, old_euid, old_suid);
  return kok();
}

KStatus Process::setgid(uint32_t gid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (!map_id(p->ns_.user->gid_map(), gid)) return kerr(KError::Inval);
  if (Ns::capable(p->ns_.user.get(), Ns::kCapSetgid)) {
    p->rgid_ = p->egid_ = p->sgid_ = gid;
    return kok();
  }
  if (gid != p->rgid_ && gid != p->sgid_) {
    return kerr(KError::Perm);
  }
  p->egid_ = gid;
  return kok();
}

KStatus Process::setegid(uint32_t gid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (!map_id(p->ns_.user->gid_map(), gid)) return kerr(KError::Inval);
  if (!Ns::capable(p->ns_.user.get(), Ns::kCapSetgid) &&
      gid != p->rgid_ && gid != p->egid_ && gid != p->sgid_) {
    return kerr(KError::Perm);
  }
  p->egid_ = gid;
  return kok();
}

namespace {

constexpr uint32_t kIdUnchanged = 0xffffffffu;

bool IdUnchanged(uint32_t id) { return id == kIdUnchanged; }

bool UidAllowed(const Process* p, uint32_t id) {
  if (IdUnchanged(id) || Ns::capable(p->ns_.user.get(), Ns::kCapSetuid)) {
    return true;
  }
  return id == p->uid() || id == p->euid() || id == p->suid();
}

bool GidAllowed(const Process* p, uint32_t id) {
  if (IdUnchanged(id) || Ns::capable(p->ns_.user.get(), Ns::kCapSetgid)) {
    return true;
  }
  return id == p->gid() || id == p->egid() || id == p->sgid();
}

}  // namespace

KStatus Process::setresuid(uint32_t ruid, uint32_t euid, uint32_t suid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  const IdMap& map = p->ns_.user->uid_map();
  if (!map_id(map, ruid, true) || !map_id(map, euid, true) ||
      !map_id(map, suid, true)) return kerr(KError::Inval);
  if (!UidAllowed(p, ruid) || !UidAllowed(p, euid) || !UidAllowed(p, suid)) {
    return kerr(KError::Perm);
  }
  uint32_t old_ruid = p->ruid_;
  uint32_t old_euid = p->euid_;
  uint32_t old_suid = p->suid_;
  if (!IdUnchanged(ruid)) {
    p->ruid_ = ruid;
  }
  if (!IdUnchanged(euid)) {
    p->euid_ = euid;
  }
  if (!IdUnchanged(suid)) {
    p->suid_ = suid;
  }
  CapsFollowUidChange(p, old_ruid, old_euid, old_suid);
  return kok();
}

KStatus Process::setresgid(uint32_t rgid, uint32_t egid, uint32_t sgid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  const IdMap& map = p->ns_.user->gid_map();
  if (!map_id(map, rgid, true) || !map_id(map, egid, true) ||
      !map_id(map, sgid, true)) return kerr(KError::Inval);
  if (!GidAllowed(p, rgid) || !GidAllowed(p, egid) || !GidAllowed(p, sgid)) {
    return kerr(KError::Perm);
  }
  if (!IdUnchanged(rgid)) {
    p->rgid_ = rgid;
  }
  if (!IdUnchanged(egid)) {
    p->egid_ = egid;
  }
  if (!IdUnchanged(sgid)) {
    p->sgid_ = sgid;
  }
  return kok();
}

KStatus Process::setgroups(int size, uintptr_t list_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  UserNamespace* user = p->ns_.user.get();
  if (!Ns::capable(user, Ns::kCapSetgid) || !user->setgroups_allowed() ||
      user->gid_map().empty()) {
    return kerr(KError::Perm);
  }
  if (size < 0 || static_cast<size_t>(size) > k_ngroups_max) {
    return kerr(KError::Inval);
  }
  uint32_t tmp[k_ngroups_max];
  if (size > 0) {
    if (list_uaddr == 0) {
      return kerr(KError::Fault);
    }
    if (!UAccess::copyin(tmp, list_uaddr,
                         static_cast<size_t>(size) * sizeof(uint32_t))) {
      return kerr(KError::Fault);
    }
  }
  for (int i = 0; i < size; ++i) {
    if (!map_id(user->gid_map(), tmp[i])) return kerr(KError::Inval);
  }
  p->ngroups_ = static_cast<uint32_t>(size);
  if (size > 0) {
    memcpy(p->groups_, tmp, static_cast<size_t>(size) * sizeof(uint32_t));
  }
  return kok();
}

KStatus Process::start() {
  if (state != PROC_LIVE || as.root == nullptr || threads != nullptr) {
    return kerr(KError::Inval);
  }
  if (proc_attach_thread(this, nullptr, stack_top) != 0) {
    return kerr(KError::Nomem);
  }
  return kok();
}

Thread* Process::find_thread(uint32_t tid) const {
  for (Thread* t = threads; t != nullptr; t = t->proc_next) {
    if (t->tid == tid) {
      return t;
    }
  }
  return nullptr;
}

void Process::for_each_alive(void (*fn)(Process* p, void* arg), void* arg) {
  IrqSave lock;
  if (proc_table == nullptr) {
    return;
  }
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p != nullptr && p->state != PROC_ZOMBIE && p->as.root != nullptr) {
      fn(p, arg);
    }
  }
}

void Process::set_init_reaper(Process* p) {
  init_reaper = p;
}

void Process::reap_orphan_zombies() {
  if (!orphan_zombie_pending) {
    return;
  }
  orphan_zombie_pending = false;
  if (proc_table == nullptr) {
    return;
  }
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p != nullptr && p->state == PROC_ZOMBIE && p->parent == nullptr &&
        p->tracer_ == nullptr) {
      proc_reap(p, nullptr);
    }
  }
}

int64_t Process::join(uint32_t pid) {
  for (;;) {
    Process* p = proc_find(pid);
    if (p == nullptr) {
      return -1;
    }
    if (p->state == PROC_ZOMBIE) {
      int status = 0;
      proc_reap(p, &status);
      reap_orphan_zombies();
      return status;
    }

    {
      IrqSave lock;
      p = proc_find(pid);
      if (p == nullptr) {
        return -1;
      }
      if (p->state == PROC_ZOMBIE) {
        continue;
      }
      p->joiner = scheduler.current;
      scheduler.current->state = THREAD_WAITING;
      thread_block();
    }
  }
}

int64_t Process::run(Process& process) {
  Process* p = &process;
  uint32_t pid = p->id;
  if (!p->start()) {
    return -1;
  }
  return join(pid);
}

KResult<int64_t> Process::fork(TrapFrame& frame) {
  return clone(frame, DAVEOS_SIGCHLD, 0, 0, 0, 0);
}

void Process::finish_vfork() {
  IrqSave lock;
  uint32_t tid = vfork_waiter_tid_;
  vfork_waiter_tid_ = 0;
  if (tid != 0 && parent) {
    Thread* waiter = parent->find_thread(tid);
    if (waiter && waiter->vfork_child == id) {
      waiter->vfork_child = 0;
      scheduler.wake(*waiter);
    }
  }
}

KResult<int64_t> Process::clone(TrapFrame& frame, uint64_t flags,
                                uintptr_t child_stack, uintptr_t parent_tid,
                                uintptr_t tls, uintptr_t child_tid) {
  CloneArgs args;
  args.flags = flags;
  args.child_stack = child_stack;
  args.parent_tid = parent_tid;
  args.pidfd = parent_tid; /* legacy clone: the one pointer slot is the pidfd */
  args.tls = tls;
  args.child_tid = child_tid;
  return clone_args(frame, args);
}

KResult<int64_t> Process::clone_args(TrapFrame& frame, const CloneArgs& args) {
  TrapFrame* tf = &frame;
  const uint64_t flags = args.flags;
  const uintptr_t child_stack = args.child_stack;
  const uintptr_t tls = args.tls;
  const uintptr_t parent_tid = args.parent_tid;
  if ((flags & DAVEOS_CLONE_THREAD) != 0) {
    if (args.ns_flags != 0) return kerr_t<int64_t>(KError::Inval);
    return clone_thread(frame, args);
  }
  const bool vfork = (flags & DAVEOS_CLONE_VFORK) != 0;
  const bool share_vm = (flags & DAVEOS_CLONE_VM) != 0;
  const bool share_fs = (flags & DAVEOS_CLONE_FS) != 0;
  constexpr uint64_t k_fork_ok = DAVEOS_CLONE_PIDFD | 0xffull |
                                 DAVEOS_CLONE_VFORK | DAVEOS_CLONE_VM |
                                 DAVEOS_CLONE_FS |
                                 DAVEOS_CLONE_SETTLS |
                                 DAVEOS_CLONE_PARENT_SETTID |
                                 DAVEOS_CLONE_CHILD_SETTID |
                                 DAVEOS_CLONE_CHILD_CLEARTID |
                                 DAVEOS_CLONE_SYSVSEM | kCloneNewNs |
                                 kCloneNewCgroup | kCloneNewUts | kCloneNewIpc |
                                 kCloneNewUser | kCloneNewPid | kCloneNewNet |
                                 DAVEOS_CLONE_INTO_CGROUP;
  const uint64_t ns_flags =
      args.ns_flags != 0 ? args.ns_flags
                         : (flags & (kNsCloneMask & ~kCloneNewTime));
  if ((flags & ~k_fork_ok) != 0 || (ns_flags & ~kNsCloneMask) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  // Process CLONE_VM is supported for vfork. The pidfd path below can
  // still fail after publication, so cannot guarantee the vfork wait.
  if ((share_vm && !vfork) || (vfork && (flags & DAVEOS_CLONE_PIDFD)) ||
      (share_fs && (ns_flags & (kCloneNewNs | kCloneNewUser))) ||
      ((flags & DAVEOS_CLONE_SYSVSEM) && (ns_flags & kCloneNewIpc))) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((flags & DAVEOS_CLONE_PIDFD) != 0 &&
      (args.pidfd == 0 || (flags & DAVEOS_CLONE_PARENT_SETTID) != 0)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((flags & DAVEOS_CLONE_PARENT_SETTID) != 0 && parent_tid == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (((flags & DAVEOS_CLONE_CHILD_SETTID) != 0 ||
       (flags & DAVEOS_CLONE_CHILD_CLEARTID) != 0) &&
      args.child_tid == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  Process* parent = current;
  if (parent == nullptr || parent->state != PROC_LIVE || tf == nullptr ||
      parent->live_threads == 0 || scheduler.current == nullptr ||
      scheduler.current->proc != parent) {
    return kerr_t<int64_t>(KError::Inval);
  }

  /* RLIMIT_NPROC is a per-real-uid task limit, so a new process counts. */
  if (nproc_blocked(parent)) {
    return kerr_t<int64_t>(KError::Again);
  }

  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  /* Releases the id if this function returns before the process is published. */
  PidHold pid_hold(id);

  auto owned = std::unique_ptr<Process>(new (std::nothrow) Process{});
  if (!owned) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  Process* child = owned.get();
  child->id = id;
  child->state = PROC_LIVE;
  child->parent = parent;
  child->entry = parent->entry;
  child->stack_top = parent->stack_top;
  child->linux_abi = parent->linux_abi;
  memcpy(child->name, parent->name, sizeof(child->name));
  child->exe_path_ = parent->exe_path_;
  child->cmdline_ = parent->cmdline_;
  child->environ_ = parent->environ_;
  memcpy(child->sig_handler, parent->sig_handler, sizeof(child->sig_handler));
  memcpy(child->sig_sa_mask, parent->sig_sa_mask, sizeof(child->sig_sa_mask));
  memcpy(child->sig_sa_flags, parent->sig_sa_flags, sizeof(child->sig_sa_flags));
  child->sig_pending = 0;
  /* Replaced with the forking thread's mask once that thread is known. */
  child->sig_mask = 0;
  child->tls_memsz = parent->tls_memsz;
  child->tls_filesz = parent->tls_filesz;
  child->tls_align = parent->tls_align;
  child->tls_file_off = parent->tls_file_off;
  child->tls_image = parent->tls_image;
  child->tls_image_len = parent->tls_image_len;
  child->tls_init_user = parent->tls_init_user;
  child->tls_init_len = parent->tls_init_len;
  memcpy(child->rlimits, parent->rlimits, sizeof(child->rlimits));
  child->syscall_allow = parent->syscall_allow;
  child->locked_bytes_ = parent->locked_bytes_;
  child->sid_ = parent->sid_;
  child->pgid_ = parent->pgid_;
  child->ctty_rdev_ = parent->ctty_rdev_;
  child->ruid_ = parent->ruid_;
  child->euid_ = parent->euid_;
  child->suid_ = parent->suid_;
  child->rgid_ = parent->rgid_;
  child->egid_ = parent->egid_;
  child->sgid_ = parent->sgid_;
  child->ngroups_ = parent->ngroups_;
  memcpy(child->groups_, parent->groups_, sizeof(child->groups_));
  child->cap_eff_ = parent->cap_eff_;
  child->cap_perm_ = parent->cap_perm_;
  child->cap_inh_ = parent->cap_inh_;
  child->cap_amb_ = parent->cap_amb_;
  child->secbits_ = parent->secbits_;
  child->timer_slack_ns_ = parent->timer_slack_ns_;
  child->exit_signal_ = static_cast<uint8_t>(flags & 0xffu);
  child->oom_score_adj = parent->oom_score_adj;

  if (share_vm) {
    child->as.share_from(parent->as);
    child->mm_ = parent->mm_;
    child->mm_next_ = parent->mm_next_;
    parent->mm_next_ = child;
  } else {
    child->mm_ = new (std::nothrow) Memory(child);
    if (!child->mm_ || !child->as.clone_from(parent->as)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    child->mm_->brk_start = parent->mm_->brk_start;
    child->mm_->brk_cur = parent->mm_->brk_cur;
    child->mm_->mmap_next = parent->mm_->mmap_next;
    child->mm_->locked = parent->mm_->locked;
    child->mm_->policy = parent->mm_->policy;
    if (auto st = child->account_new_charge(); !st) {
      child->as.destroy();
      return kerr_t<int64_t>(st.error());
    }
    if (auto st = child->copy_private_maps_from(parent); !st) {
      child->as.destroy();
      return kerr_t<int64_t>(st.error());
    }
    if (auto st = child->copy_shared_maps_from(parent); !st) {
      child->as.destroy();
      return kerr_t<int64_t>(st.error());
    }
  }
  if (!child->fds.clone_from(parent->fds, share_fs)) {
    child->as.destroy();
    return kerr_t<int64_t>(KError::Nomem);
  }
  /* Inherit DynLoad link map so zygote preloads are not remapped. */
  if (auto st = DynLoad::clone_link_map(parent, child); !st) {
    child->fds.clear();
    child->as.destroy();
    return kerr_t<int64_t>(st.error());
  }
  proc_table_insert(std::move(owned));
  pid_hold.id = 0;  // Publication transfers ownership even if vfork is reaped.
  children_insert(parent, child);
  if (!parent->ns_.attached()) {
    (void)Ns::attach_initial(parent);
  }
  if (auto st = Ns::clone_into(child, parent, ns_flags); !st) {
    children_remove(parent, child);
    child->fds.clear();
    proc_free_dyn_objects(child);
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(st.error());
  }

  void* kstack = thread_alloc_kstack();
  if (kstack == nullptr) {
    children_remove(parent, child);
    child->fds.clear();
    proc_free_dyn_objects(child);
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(KError::Nomem);
  }

  uintptr_t top =
      (reinterpret_cast<uintptr_t>(kstack) + THREAD_KSTACK_SIZE) &
      ~(uintptr_t)0xf;
  TrapFrame* cf = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memcpy(cf, tf, sizeof(*cf));
  cf->x[0] = 0; /* clone/fork return value in the child */

  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    thread_free_kstack(kstack);
    children_remove(parent, child);
    child->fds.clear();
    proc_free_dyn_objects(child);
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(KError::Nomem);
  }

  Thread* self = scheduler.current;
  t->name = "user";
  assign_user_sched(t, self);
  t->user_sp = child_stack != 0 ? child_stack : cpu_get_user_sp();
  t->kstack = kstack;
  t->kstack_size = THREAD_KSTACK_SIZE;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->sp = cf;
  t->tls_base = 0;
  t->tls_size = 0;
  t->user_tls = (flags & DAVEOS_CLONE_SETTLS) ? tls : cpu_get_user_tls();
  t->ustack_base = 0;
  t->ustack_size = 0;
  // fork retains the calling thread's stack, including a worker stack.
  // clone's explicit child SP alone does not specify an allocation size.
  t->stack_low = child_stack == 0 ? self->stack_low : 0;
  t->stack_bytes = child_stack == 0 ? self->stack_bytes : 0;
  t->stack_guard = child_stack == 0 ? self->stack_guard : 0;
  t->sig_ss_sp = self->sig_ss_sp;
  t->sig_ss_size = self->sig_ss_size;
  t->sig_ss_flags = self->sig_ss_flags;
  UThread::link(child, t, true);
  t->sig_mask = self->sig_mask;
  child->sig_mask = self->sig_mask;
  /* Tid words are written before the child can run. CHILD_SETTID is the
   * child's address space (a shared page is the same frame). */
  int32_t child_pid = static_cast<int32_t>(
      Ns::pid_in(child, parent->ns_.attached() ? parent->ns_.pid.get()
                                               : nullptr));
  if (child_pid == 0) {
    child_pid = static_cast<int32_t>(child->id);
  }
  bool settid_ok = true;
  /* Capture both tids before any copyout: the copies can sleep, after
   * which |t| must not be read without re-validating the child. */
  const int32_t child_local_tid = static_cast<int32_t>(t->tid);
  const uint32_t child_id = id;
  if ((flags & DAVEOS_CLONE_PARENT_SETTID) != 0) {
    settid_ok =
        UAccess::copyout(parent_tid, &child_pid, sizeof(child_pid)).has_value();
  }
  if (settid_ok && (flags & DAVEOS_CLONE_CHILD_SETTID) != 0) {
    settid_ok = UAccess::copyout_process(child, args.child_tid, &child_local_tid,
                                         sizeof(child_local_tid))
                    .has_value();
  }
  /* A sibling thread may have killed and reaped the child while a copyout
   * slept. If the child is no longer in the table, |child| and |t| may
   * already be freed: touch neither. (Pointer comparison only.) */
  if (Process::find(child_id) != child) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (settid_ok && (flags & DAVEOS_CLONE_CHILD_CLEARTID) != 0) {
    t->clear_tid_uaddr = args.child_tid;
  }
  Cgroup* into = nullptr;
  if ((flags & DAVEOS_CLONE_INTO_CGROUP) != 0) {
    auto f = parent->fds.file_ref(args.cgroup_fd);
    into = f ? CgroupCtl::from_file(f.get()) : nullptr;
    if (into == nullptr) {
      settid_ok = false;
    }
  }
  bool attached = false;
  if (settid_ok) {
    attached = into != nullptr ? CgroupCtl::attach_to(child, into)
                               : CgroupCtl::attach_parent(child, parent);
  }
  if (!settid_ok || !attached) {
    UThread::unlink(child, t);
    scheduler.free_thread(*t);
    thread_free_kstack(kstack);
    children_remove(parent, child);
    child->fds.clear();
    proc_free_dyn_objects(child);
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(settid_ok ? KError::Again : KError::Fault);
  }
  if (self) {
    Landlock::inherit(*t, *self);
#if DAVEOS_CONFIG_BPF
    Seccomp::inherit(*t, *self);
#endif
  }
  sysvipc_on_fork(parent, child);
  /* The child exists from here on. A later failure must not fork again. */
  self->mem_no_retry = 1;
  if (vfork) {
    child->vfork_waiter_tid_ = self->tid;
    self->vfork_child = id;
  }
  scheduler.make_ready(*t);

  if ((flags & DAVEOS_CLONE_PIDFD) != 0) {
    auto pfd = PidFd::create(child);
    if (!pfd) {
      /* Child already runnable — best-effort; report Nomem to parent. */
      return kerr_t<int64_t>(KError::Nomem);
    }
    auto f = File::open_pidfd(std::move(pfd));
    if (!f) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    auto installed = parent->fds.adopt_file(f.release());
    if (!installed) {
      return kerr_t<int64_t>(installed.error());
    }
    int32_t fd = *installed;
    if (!UAccess::copyout(args.pidfd, &fd, sizeof(fd))) {
      (void)parent->fds.close(fd);
      return kerr_t<int64_t>(KError::Fault);
    }
  }

  auto event = Ptrace::maybe_fork_event(parent, child, flags, child_pid);
  if (!vfork) return event;
  if (kis_block(event)) {
    thread_block();
    self->has_block_result = 0;
  }
  // A signal, kick or tracer resume can wake a waiting thread. Recheck
  // completion before returning to user mode. Teardown needs the child ID
  // if a sibling cancels this wait to exec or exit the process.
  for (;;) {
    IrqSave lock;
    if (!self->vfork_child || (self->uflags & THREAD_UF_EXIT_REQ)) break;
    self->state = THREAD_WAITING;
    thread_block();
  }
  self->sp = tf;
  return static_cast<int64_t>(child_pid);
}

KResult<int> Process::pidfd_open(uint32_t pid, unsigned flags) {
  if ((flags & ~DAVEOS_PIDFD_NONBLOCK) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  Process* target = Ns::find_visible(pid);
  if (target == nullptr ||
      (target->state != PROC_LIVE && target->state != PROC_STOPPED &&
       target->state != PROC_ZOMBIE)) {
    return kerr_t<int>(KError::NotFound);
  }
  auto pfd = PidFd::create(target);
  if (!pfd) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open_pidfd(std::move(pfd));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  if (current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return current->fds.adopt_file(f.release());
}

KStatus Process::pidfd_send_signal(int pidfd, int sig) {
  if (current == nullptr) {
    return kerr(KError::Inval);
  }
  File* f = current->fds.file(pidfd);
  PidFd* pfd = f != nullptr ? f->pidfd() : nullptr;
  if (pfd == nullptr) {
    return kerr(KError::Inval);
  }
  return pfd->send_signal(sig);
}

KResult<int> Process::pidfd_getfd(int pidfd, int targetfd, unsigned flags) {
  if (current == nullptr || flags != 0) {
    return kerr_t<int>(KError::Inval);
  }
  File* f = current->fds.file(pidfd);
  PidFd* pfd = f != nullptr ? f->pidfd() : nullptr;
  if (pfd == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  Process* target = proc_find(pfd->pid());
  if (target == nullptr ||
      (target->state != PROC_LIVE && target->state != PROC_STOPPED)) {
    return kerr_t<int>(KError::NotFound);
  }
  if (target != current && !Ptrace::may_attach(current, target)) {
    return kerr_t<int>(KError::Perm);
  }
  File* remote = target->fds.file(targetfd);
  if (remote == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  /* Linux: the new descriptor is always close-on-exec. */
  return current->fds.share_file(remote, true);
}

KStatus Process::pidfd_getfds(int pidfd, uintptr_t fds_uaddr, size_t count,
                              unsigned flags) {
  if (current == nullptr || flags != 0 || count > DAVEOS_NR_OPEN_MAX) {
    return kerr(KError::Inval);
  }
  if (count == 0) {
    return kok();
  }
  if (fds_uaddr == 0) {
    return kerr(KError::Fault);
  }
  File* f = current->fds.file(pidfd);
  PidFd* pfd = f != nullptr ? f->pidfd() : nullptr;
  if (pfd == nullptr) {
    return kerr(KError::Inval);
  }
  Process* target = proc_find(pfd->pid());
  if (target == nullptr ||
      (target->state != PROC_LIVE && target->state != PROC_STOPPED)) {
    return kerr(KError::NotFound);
  }
  if (target != current && !Ptrace::may_attach(current, target)) {
    return kerr(KError::Perm);
  }
  auto src = std::unique_ptr<int[]>(new (std::nothrow) int[count]);
  auto out = std::unique_ptr<int[]>(new (std::nothrow) int[count]);
  if (!src || !out) {
    return kerr(KError::Nomem);
  }
  if (!UAccess::copyin(src.get(), fds_uaddr, count * sizeof(int))) {
    return kerr(KError::Fault);
  }
  /* The copyin above can sleep; the target may have been reaped meanwhile.
   * Re-resolve by pid (pointer comparison only, no dereference) before
   * touching target->fds. No sleeping call follows before the loop ends. */
  if (proc_find(pfd->pid()) != target ||
      (target->state != PROC_LIVE && target->state != PROC_STOPPED)) {
    return kerr(KError::NotFound);
  }
  size_t made = 0;
  KError err = KError::Ok;
  for (size_t i = 0; i < count; i++) {
    File* remote = target->fds.file(src[static_cast<size_t>(i)]);
    if (remote == nullptr) {
      err = KError::Inval;
      break;
    }
    auto local = current->fds.share_file(remote, /*cloexec=*/true);
    if (!local) {
      err = local.error();
      break;
    }
    out[made] = *local;
    made++;
  }
  if (err != KError::Ok) {
    for (size_t i = 0; i < made; i++) {
      (void)current->fds.close(out[i]);
    }
    return kerr(err);
  }
  if (!UAccess::copyout(fds_uaddr, out.get(), count * sizeof(int))) {
    for (size_t i = 0; i < made; i++) {
      (void)current->fds.close(out[i]);
    }
    return kerr(KError::Fault);
  }
  return kok();
}

KResult<int64_t> Process::waitid_el0(int idtype, uint32_t id,
                                     uintptr_t infop_uaddr, int options) {
  if ((options & ~(DAVEOS_WNOHANG | DAVEOS_WEXITED | DAVEOS_WALL |
                   DAVEOS_WNOWAIT)) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((options & DAVEOS_WEXITED) == 0) {
    /* Require WEXITED for this subset. */
    return kerr_t<int64_t>(KError::Inval);
  }
  if (idtype == DAVEOS_P_PIDFD) {
    if (current == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    File* f = current->fds.file(static_cast<int>(id));
    PidFd* pfd = f != nullptr ? f->pidfd() : nullptr;
    if (pfd == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    return pfd->wait_uaddr(infop_uaddr, options);
  }
  if (idtype == DAVEOS_P_PID) {
    if (id == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    /* Reuse waitpid; translate status into siginfo on success. */
    int status = 0;
    Process* child = Ns::find_visible(id);
    if (child == nullptr || current == nullptr || child->parent != current) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (child->state == PROC_ZOMBIE) {
      if ((options & DAVEOS_WNOWAIT) != 0) {
        status = child->exit_status;
      } else {
        proc_reap(child, &status);
      }
      if (infop_uaddr != 0) {
        DaveosSiginfo info{};
        info.si_signo = DAVEOS_SIGCHLD;
        info.si_pid = static_cast<int32_t>(id);
        if (daveos_wait_signaled(status)) {
          info.si_code = DAVEOS_CLD_KILLED;
          info.si_status = daveos_wait_term_sig(status);
        } else {
          info.si_code = DAVEOS_CLD_EXITED;
          info.si_status = daveos_wait_exit_code(status);
        }
        if (!UAccess::copyout(infop_uaddr, &info, sizeof(info))) {
          return kerr_t<int64_t>(KError::Fault);
        }
      }
      return static_cast<int64_t>(0);
    }
    if ((options & DAVEOS_WNOHANG) != 0) {
      if (infop_uaddr != 0) {
        DaveosSiginfo empty{};
        if (!UAccess::copyout(infop_uaddr, &empty, sizeof(empty))) {
          return kerr_t<int64_t>(KError::Fault);
        }
      }
      return static_cast<int64_t>(0);
    }
    {
      IrqSave lock;
      current->wait_pid = child->id;
      current->wait_options = options;
      current->wait_status_uaddr = 0;
      current->wait_infop_uaddr = infop_uaddr;
      current->wait_thread = scheduler.current;
      thread_arm_io_cancel(*scheduler.current, &cancel_proc_wait_io,
                           static_cast<Process*>(current));
      scheduler.current->state = THREAD_WAITING;
    }
    return kerr_t<int64_t>(KError::IoBlock);
  }
  return kerr_t<int64_t>(KError::Inval);
}

struct ExecFileCtx {
  Filesystem* fs = nullptr;
  FsNodeId id = 0;
  bool profile = false;
  uint64_t read_ticks = 0;
  size_t bytes = 0;
};

bool exec_read_file(void* ctx, uint64_t offset, void* dst, size_t len) {
  auto* file = static_cast<ExecFileCtx*>(ctx);
  if (file == nullptr || file->fs == nullptr || dst == nullptr || len == 0) {
    return false;
  }
  uint64_t start = file->profile ? timer.count() : 0;
  auto n = file->fs->read_kernel(file->id, static_cast<size_t>(offset), dst, len);
  if (file->profile) {
    file->read_ticks += timer.count() - start;
    file->bytes += len;
  }
  return n && *n == len;
}

/*
 * A running desktop already uses much of the fixed 64 MiB kernel heap, so
 * copying a tens-of-MiB ET_EXEC into that heap fails and exec returns Nomem.
 * Keep only the header and program headers; PT_LOAD is read straight into
 * the new address space.
 */
/* Linux BINPRM_BUF_SIZE: only the first 256 bytes of a script are scanned. */
constexpr size_t kShebangBuf = 256;
constexpr int kMaxShebangDepth = 4;

bool image_starts_elf(std::span<const uint8_t> image) {
  return image.size() >= 4 && image[0] == ELFMAG0 && image[1] == ELFMAG1 &&
         image[2] == ELFMAG2 && image[3] == ELFMAG3;
}

/*
 * Parse "#!interpreter [arg]" from the start of |image|. |interp| and |arg|
 * are NUL-terminated; |has_arg| is set when a second token is present.
 */
bool parse_shebang(std::span<const uint8_t> image, char* interp,
                   size_t interp_len, char* arg, size_t arg_len,
                   bool* has_arg) {
  if (interp == nullptr || interp_len < 2 || arg == nullptr || arg_len < 2 ||
      has_arg == nullptr || image.size() < 2 || image[0] != '#' ||
      image[1] != '!') {
    return false;
  }
  *has_arg = false;
  arg[0] = '\0';
  size_t n = image.size() < kShebangBuf ? image.size() : kShebangBuf;
  size_t end = 2;
  while (end < n && image[end] != '\n' && image[end] != '\0') {
    end++;
  }
  size_t i = 2;
  while (i < end && (image[i] == ' ' || image[i] == '\t')) {
    i++;
  }
  if (i >= end) {
    return false;
  }
  size_t start = i;
  while (i < end && image[i] != ' ' && image[i] != '\t') {
    i++;
  }
  size_t len = i - start;
  if (len == 0 || len + 1 > interp_len) {
    return false;
  }
  memcpy(interp, image.data() + start, len);
  interp[len] = '\0';
  while (i < end && (image[i] == ' ' || image[i] == '\t')) {
    i++;
  }
  if (i < end) {
    size_t a0 = i;
    while (i < end && image[i] != ' ' && image[i] != '\t') {
      i++;
    }
    size_t alen = i - a0;
    if (alen > 0 && alen + 1 <= arg_len) {
      memcpy(arg, image.data() + a0, alen);
      arg[alen] = '\0';
      *has_arg = true;
    }
  }
  return interp[0] != '\0';
}

bool exec_compact_interp_elf(ExecFileCtx* file, size_t file_size,
                             std::unique_ptr<uint8_t[]>* owned, char* interp,
                             size_t interp_len) {
  if (file == nullptr || owned == nullptr || interp == nullptr ||
      interp_len < 2) {
    return false;
  }
  Elf64_Ehdr eh{};
  if (!exec_read_file(file, 0, &eh, sizeof(eh))) {
    return false;
  }
  if (eh.e_ident[EI_MAG0] != ELFMAG0 || eh.e_ident[EI_MAG1] != ELFMAG1 ||
      eh.e_ident[EI_MAG2] != ELFMAG2 || eh.e_ident[EI_MAG3] != ELFMAG3 ||
      eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
      (eh.e_type != ElfAbi::kEtExec && eh.e_type != ElfAbi::kEtDyn) ||
      eh.e_machine != ELF_MACHINE_NATIVE) {
    return false;
  }
  if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 ||
      eh.e_phnum > 64) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh.e_phnum) * sizeof(Elf64_Phdr);
  if (eh.e_phoff > file_size || eh.e_phoff + ph_bytes > file_size) {
    return false;
  }
  std::unique_ptr<uint8_t[]> phdrs(new (std::nothrow) uint8_t[ph_bytes]);
  if (!phdrs || !exec_read_file(file, eh.e_phoff, phdrs.get(), ph_bytes)) {
    return false;
  }
  const auto* ph = reinterpret_cast<const Elf64_Phdr*>(phdrs.get());
  bool found = false;
  for (Elf64_Half i = 0; i < eh.e_phnum; i++) {
    if (ph[i].p_type != PT_INTERP) {
      continue;
    }
    if (ph[i].p_filesz == 0 || ph[i].p_filesz >= interp_len ||
        ph[i].p_offset > file_size ||
        ph[i].p_offset + ph[i].p_filesz > file_size) {
      return false;
    }
    if (!exec_read_file(file, ph[i].p_offset, interp,
                        static_cast<size_t>(ph[i].p_filesz))) {
      return false;
    }
    interp[ph[i].p_filesz] = '\0';
    found = interp[0] != '\0';
    break;
  }
  if (!found) {
    return false;
  }
  eh.e_phoff = sizeof(Elf64_Ehdr);
  size_t total = sizeof(eh) + ph_bytes;
  owned->reset(new (std::nothrow) uint8_t[total]);
  if (!*owned) {
    return false;
  }
  memcpy(owned->get(), &eh, sizeof(eh));
  memcpy(owned->get() + sizeof(eh), phdrs.get(), ph_bytes);
  return true;
}

KStatus Process::exec(const char* path, uintptr_t argv_uaddr,
                           uintptr_t envp_uaddr, TrapFrame& frame,
                           Vnode* image_file, Vnode* first_dir) {
  TrapFrame* tf = &frame;
  if (state != PROC_LIVE || live_threads == 0 || path == nullptr ||
      path[0] == '\0' || scheduler.current == nullptr ||
      scheduler.current->proc != this) {
    return kerr(KError::Inval);
  }
  /* Linux: exec terminates all other threads in the process. */
  UThread::kill_others(this, scheduler.current);
  while (UThread::others_remain(this, scheduler.current)) {
    exit_waiter_ = scheduler.current;
    scheduler.current->state = THREAD_WAITING;
    thread_block();
  }
  exit_waiter_ = nullptr;

  std::vector<std::string> argv;
  std::vector<std::string> envp;
  size_t arg_budget = k_exec_arg_max;
  if (auto st = copy_user_strvec(argv_uaddr, &arg_budget, &argv); !st) {
    return st;
  }
  if (auto st = copy_user_strvec(envp_uaddr, &arg_budget, &envp); !st) {
    return st;
  }

  /*
   * Resolve |path|, then follow "#!" lines like Linux binfmt_script: rewrite
   * argv to [interpreter, optional-arg, script, ...old argv[1..]] and load the
   * interpreter instead. AT_EXECFN / exe_path keep the original script path.
   */
  char load_path_buf[VFS_NAME_MAX];
  const char* load_path = path;
  char exe_abs[VFS_NAME_MAX];
  const char* exe_store = path;

  std::unique_ptr<uint8_t[]> owned;
  std::span<const uint8_t> image;
  uint32_t file_mode = 0;
  /* Above this, the file is mapped from disk instead of copied into the heap. */
  constexpr size_t k_exec_slurp_max = 1u << 20;
  bool streamed = false;
  size_t stream_file_size = 0;
  ExecFileCtx stream_file{};
  bool page_text = true;
  constexpr std::string_view profile_key = "DAVEOS_EXEC_PROFILE=";
  for (const auto& s : envp) {
    if (s == "DAVEOS_EXEC_PROFILE=1" ||
        (!argv.empty() && s.starts_with("DAVEOS_EXEC_PROFILE=/") &&
         std::string_view(s).substr(profile_key.size()) == argv[0])) {
      stream_file.profile = true;
    } else if (s == "DAVEOS_EXEC_PAGING=0") {
      page_text = false;
    }
  }
  uint64_t load_start = stream_file.profile ? timer.count() : 0;
  KRefPtr<Filesystem::ExecLease> pin;
  char interp[128]{};
  KRefPtr<Vnode> vn;

  for (int shebang_depth = 0;; shebang_depth++) {
    if (image_file != nullptr) {
      vn = KRefPtr<Vnode>::share(image_file);
      image_file = nullptr;
      if (vfs.format_path(vn.get(), exe_abs, sizeof(exe_abs))) {
        exe_store = exe_abs;
      }
    } else {
      Vnode* base = first_dir != nullptr ? first_dir : fds.cwd();
      first_dir = nullptr;
      if (shebang_depth == 0) {
        // /proc/self/exe and the loader's $ORIGIN refer to the resolved
        // executable, even when the caller used a symlink or a relative path.
        if (vfs.realpath(load_path, base, exe_abs, sizeof(exe_abs), &vn)) {
          exe_store = exe_abs;
        }
      } else {
        vn = vfs.lookup(load_path, base, true);
      }
    }
    if (!vn) {
      return kerr(KError::NotFound);
    }
    if (vn->kind() != VnodeKind::Reg) {
      return kerr(KError::Inval);
    }
    if (vn->exec_denied() || !Landlock::allows(vn.get(), Landlock::Execute)) {
      return kerr(KError::Acces);
    }
    owned.reset();
    image = {};
    streamed = false;
    stream_file_size = 0;
    stream_file.fs = nullptr;
    stream_file.id = 0;
    stream_file.read_ticks = 0;
    stream_file.bytes = 0;
    pin.reset();
    interp[0] = '\0';
    file_mode = vn->mode();

    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      // Sample file size only after earlier writes have finished.
      if (page_text) pin = vn->fs()->pin_exec(vn->fs_id());
      DaveWireStatus st{};
      if (auto s = vn->fs()->inode_status(vn->fs_id(), &st); !s) {
        return s;
      }
      file_mode = st.mode;
      size_t sz = static_cast<size_t>(st.size);
      if (sz <= k_exec_slurp_max || sz < ElfLoader::kMinPagedText) pin.reset();
      if (sz == 0 || sz > VFS_DISK_EXEC_MAX) {
        return kerr(KError::Inval);
      }
      if (sz > k_exec_slurp_max) {
        stream_file.fs = vn->fs();
        stream_file.id = vn->fs_id();
        if (exec_compact_interp_elf(&stream_file, sz, &owned, interp,
                                    sizeof(interp))) {
          streamed = true;
          stream_file_size = sz;
          image = {owned.get(),
                   sizeof(Elf64_Ehdr) +
                       static_cast<size_t>(
                           reinterpret_cast<Elf64_Ehdr*>(owned.get())->e_phnum) *
                           sizeof(Elf64_Phdr)};
        }
      }
      if (!streamed) {
        if (sz > VFS_DISK_FILE_MAX) {
          return kerr(KError::Inval);
        }
        owned.reset(new (std::nothrow) uint8_t[sz]);
        if (!owned) {
          return kerr(KError::Nomem);
        }
        auto n = vn->fs()->read_kernel(vn->fs_id(), 0, owned.get(), sz);
        if (!n || *n != sz) {
          return kerr(KError::Inval);
        }
        image = {owned.get(), sz};
      }
    } else if (vn->has_shm_pages()) {
      size_t sz = vn->size();
      if (sz == 0 || sz > k_exec_slurp_max) {
        return kerr(KError::Inval);
      }
      owned.reset(new (std::nothrow) uint8_t[sz]);
      if (!owned) {
        return kerr(KError::Nomem);
      }
      size_t done = 0;
      while (done < sz) {
        void* page = vn->shm_page(done / PAGE_SIZE);
        if (page == nullptr) {
          return kerr(KError::Inval);
        }
        size_t off = done % PAGE_SIZE;
        size_t n = PAGE_SIZE - off;
        if (n > sz - done) {
          n = sz - done;
        }
        memcpy(owned.get() + done, static_cast<uint8_t*>(page) + off, n);
        done += n;
      }
      image = {owned.get(), sz};
    } else {
      if (vn->data() == nullptr || vn->size() == 0) {
        return kerr(KError::Inval);
      }
      image = vn->bytes();
    }

    if (image_starts_elf(image) || streamed) {
      break;
    }
    if (shebang_depth >= kMaxShebangDepth) {
      return kerr(KError::Inval);
    }
    char sb_interp[kShebangBuf]{};
    char sb_arg[kShebangBuf]{};
    bool has_arg = false;
    if (!parse_shebang(image, sb_interp, sizeof(sb_interp), sb_arg,
                       sizeof(sb_arg), &has_arg)) {
      return kerr(KError::Inval);
    }

    char script_abs[VFS_NAME_MAX];
    const char* script_arg = load_path;
    if (vfs.format_path(vn.get(), script_abs, sizeof(script_abs))) {
      script_arg = script_abs;
    }
    std::vector<std::string> neu_argv;
    neu_argv.reserve(argv.size() + 2);
    neu_argv.emplace_back(sb_interp);
    if (has_arg) {
      neu_argv.emplace_back(sb_arg);
    }
    neu_argv.emplace_back(script_arg);
    for (size_t i = 1; i < argv.size(); i++) {
      neu_argv.push_back(std::move(argv[i]));
    }
    argv = std::move(neu_argv);

    size_t ilen = strlen(sb_interp);
    if (ilen + 1 > sizeof(load_path_buf)) {
      return kerr(KError::Inval);
    }
    memcpy(load_path_buf, sb_interp, ilen + 1);
    load_path = load_path_buf;
  }

  ElfLoader elf(image);
  /* The interpreter path may take ownership of the header buffer. */
  auto tls = elf.tls_info();
  const bool has_interp =
      streamed || elf.interp_path(interp, sizeof(interp));
  const bool dynamic = !has_interp && DynLoad::image_has_dynamic(image);
  size_t stack_pages =
      exec_stack_pages(argv, envp, !dynamic, strlen(path));
  if (stack_pages < USER_STACK_INIT_PAGES) {
    stack_pages = USER_STACK_INIT_PAGES;
  }

  AddrSpace neu;
  if (!neu.create()) {
    return kerr(KError::Nomem);
  }

  /* Drop prior link-map before replacing the address space. */
  proc_free_dyn_objects(this);

  uintptr_t new_entry = 0;
  ExecAuxv aux{};
  if (!has_interp && !dynamic) {
    if (!elf.valid() || !elf.load_into(neu)) {
      neu.destroy();
      return kerr(KError::Inval);
    }
    new_entry = elf.entry();
  }
  uint64_t map_start = stream_file.profile ? timer.count() : 0;
  uint64_t header_ticks = stream_file.read_ticks;
  ElfLoader::DeferredText text{};
  std::unique_ptr<PrivateFileMap> new_maps;
  uintptr_t streamed_pie_bias = 0;
  if (streamed) {
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
    if (eh->e_type == ElfAbi::kEtDyn) {
      streamed_pie_bias = pie_load_base(neu, image);
      if (streamed_pie_bias == 0) {
        neu.destroy();
        return kerr(KError::Nomem);
      }
    }
    if (auto st = elf.load_from_reader(neu, stream_file_size, exec_read_file,
                                       &stream_file, pin ? &text : nullptr,
                                       streamed_pie_bias);
        !st) {
      neu.destroy();
      return st;
    }
    if (text.end != 0) {
      new_maps.reset(new (std::nothrow) PrivateFileMap{});
      if (!new_maps) {
        neu.destroy();
        return kerr(KError::Nomem);
      }
      new_maps->start = text.start;
      new_maps->end = text.end;
      new_maps->file_off = text.file_off;
      new_maps->vn = vn;
      new_maps->text = std::move(pin);
      if (stream_file.profile) {
        new_maps->profile.reset(new (std::nothrow) DaveOsExecProfile{});
        size_t npages = (text.end - text.start) / PAGE_SIZE;
        size_t nbytes = (npages + 7) / 8;
        if (npages != 0 && nbytes != 0) {
          new_maps->touch_bits.reset(new (std::nothrow) uint8_t[nbytes]());
          if (new_maps->touch_bits) {
            new_maps->touch_npages = npages;
          }
        }
      }
    }
  }
  uint64_t map_end = stream_file.profile ? timer.count() : 0;
  if (!map_user_stack(neu, stack_pages) || !map_user_helpers(neu)) {
    neu.destroy();
    return kerr(KError::Nomem);
  }

  /*
   * Park the old image, install the prepared space, then finish loading.
   * On failure restore the old AS so execve can return an errno instead of
   * resuming into a torn-down mapping (SIGSEGV at the SVC return).
   */
  Memory* prepared = new (std::nothrow) Memory(this);
  if (!prepared) {
    neu.destroy();
    return kerr(KError::Nomem);
  }
  exec_old_as_.swap(as);
  as.swap(neu);
  /* DynLoad reads the main's dynamic tags through copyin_process before
   * entering EL0. Faults must already see the new image's file records. */
  exec_old_mm_ = mm_;
  mm_ = prepared;
  mm_->private_maps = std::move(new_maps);
  if (has_interp) {
    auto loaded = load_with_interpreter(this, image, interp, path,
                                        std::move(owned), streamed,
                                        streamed_pie_bias);
    if (!loaded) {
      proc_free_dyn_objects(this);
      finish_exec_memory(false);
      return kerr(loaded.error());
    }
    new_entry = loaded->entry;
    aux = loaded->aux;
  } else if (dynamic) {
    const char* base = path;
    for (const char* s = path; *s != '\0'; s++) {
      if (*s == '/') {
        base = s + 1;
      }
    }
    auto dyn = load_dynamic_main(this, image, base, path);
    if (!dyn) {
      proc_free_dyn_objects(this);
      finish_exec_memory(false);
      return kerr(dyn.error());
    }
    new_entry = *dyn;
  } else {
    if (auto st = populate_static_auxv(this, elf, path, &aux); !st) {
      finish_exec_memory(false);
      return kerr(st.error());
    }
  }
  as.activate();
  finish_exec_memory(true);
  sysvipc_on_exit(this);
  (void)account_new_charge();
  entry = new_entry;
  linux_abi = has_interp && linux_interpreter(interp);
  /*
   * Do not clear dso_next here: load_with_interpreter advances it past the
   * fixed-address ld.so so subsequent dlopen (libcdaveos.so) does not reuse
   * USER_DSO_BASE. proc_free_dyn_objects already reset it before the load.
   */
  set_proc_name(this, path);
  exe_path_.assign(exe_store != nullptr ? exe_store : "");
  cmdline_.clear();
  for (const auto& s : argv) {
    cmdline_.append(s);
    cmdline_.push_back('\0');
  }
  environ_.clear();
  for (const auto& s : envp) {
    environ_.append(s);
    environ_.push_back('\0');
  }
  memset(sig_handler, 0, sizeof(sig_handler));
  memset(sig_sa_mask, 0, sizeof(sig_sa_mask));
  memset(sig_sa_flags, 0, sizeof(sig_sa_flags));
  sig_pending = 0;
  sig_mask = 0;
  clear_sig_queues();
  clear_timers();
  if (scheduler.current != nullptr) {
    scheduler.current->sig_mask = 0;
    scheduler.current->sig_pending = 0;
    scheduler.current->sig_ss_sp = 0;
    scheduler.current->sig_ss_size = 0;
    scheduler.current->sig_ss_flags = DAVEOS_SS_DISABLE;
  }

  tls_memsz = tls.memsz;
  tls_filesz = tls.filesz;
  tls_align = tls.align;
  tls_file_off = tls.file_off;
  /* Image buffer is temporary; exec TLS is all .tbss for our demos. */
  tls_image = nullptr;
  tls_image_len = 0;
  /* The new image has its own loader; its TLS image is set by SET_TP. */
  tls_init_user = 0;
  tls_init_len = 0;
  if (tls.filesz > 0) {
    /* Keep a private copy of the TLS template for later THREAD_CREATE. */
    /* filesz is typically 0 for DaveOS libc today. */
  }

  auto sp = write_exec_stack(this, argv, envp, aux.enabled ? &aux : nullptr);
  if (!sp) {
    return kerr(KError::Fault);
  }
  stack_top = *sp;
  Thread* self = scheduler.current;
  self->ustack_base = 0;
  self->ustack_size = 0;
  self->stack_low = USER_STACK_LIMIT;
  self->stack_bytes = USER_STACK_MAX;
  self->stack_guard = 0;
  if (self->tls_base != 0) {
    self->tls_base = 0;
    self->tls_size = 0;
  }
  uintptr_t tls_base = 0;
  size_t tls_size = 0;
  uint64_t tp = 0;
  if (auto st = UThread::alloc_tls(this, &tls_base, &tls_size, &tp); !st) {
    return st;
  }
  self->tls_base = tls_base;
  self->tls_size = tls_size;
  self->user_tls = tp;
  cpu_set_user_tls(tp);

  /* Past the point of no return for the new image: drop FD_CLOEXEC fds. */
  fds.close_cloexec();

  /* setuid/setgid bits: file owner is root until inode uid/gid are wired. */
  const bool no_privs = self->no_new_privs || self->attachment || tracer_;
  if (!no_privs && (file_mode & VFS_S_ISUID) != 0 &&
      ns_.user->uid_map().to_ns(0)) {
    euid_ = suid_ = 0;
  }
  if (!no_privs && (file_mode & VFS_S_ISGID) != 0 &&
      ns_.user->gid_map().to_ns(0)) {
    egid_ = sgid_ = 0;
  }
  const uint64_t old_permitted = cap_perm_;
  ExecCapabilities(this);
  if (no_privs) {
    cap_perm_ &= old_permitted;
    cap_eff_ &= cap_perm_;
  }

  memset(tf, 0, sizeof(*tf));
  tf->elr = new_entry;
  trap_init_user(tf);

  self->user_sp = stack_top;
  self->sp = tf;
  cpu_set_user_sp(stack_top);
  // A worker that execs replaces the old leader. Publish the new identity
  // before TRACEEXEC; process-wide stops are addressed by the visible PID.
  thread = self;
  self->tid = Ns::pid_in(this, ns_.pid.get());
  self->uflags = (self->uflags & THREAD_UF_EXIT_REQ) | THREAD_UF_MAIN;
  self->clear_tid_uaddr = 0;
  // All fallible setup is complete. A failed exec must not release vfork.
  finish_vfork();
  if (streamed && stream_file.profile) {
    uint64_t map_ticks =
        map_end - map_start - (stream_file.read_ticks - header_ticks);
    auto stats = exec_profile(false);
    char line[160];
    snprintf(line, sizeof(line),
             "exec: %s us total=%lu read=%lu map=%lu bytes=%lu deferred=%lu\n",
             name,
             timer.cnt_to_ns(timer.count() - load_start) / 1000,
             (timer.cnt_to_ns(stream_file.read_ticks) + stats.read_ns) / 1000,
             timer.cnt_to_ns(map_ticks) / 1000, stream_file.bytes + stats.bytes,
             text.end - text.start);
    uart.puts(line);
#ifdef DAVEOS_BOARD_RPI4
    PiArmClock::report();
#endif
  }
  procfs.check_exec(this);
  return kok();
}

KResult<int> Process::getprocs(uintptr_t buf_uaddr, int max) {
  if (buf_uaddr == 0 || max <= 0) {
    return kerr_t<int>(KError::Inval);
  }
  int n = 0;
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  for (size_t i = 0; i < proc_table->size() && n < max; i++) {
    Process* p = (*proc_table)[i].get();
    if (p == nullptr) {
      continue;
    }
    if (!Ns::visible_in_current_pidns(p)) continue;
    DaveOsProcInfo row{};
    row.pid = Ns::visible_pid(p);
    row.ppid = Ns::visible_pid(p->parent);
    row.state = static_cast<uint32_t>(p->state);
    memcpy(row.name, p->name, sizeof(row.name));
    /*
     * Copy under the table lock so the row stays consistent; brief user
     * copyout with IRQs masked is fine for these small structs.
     */
    if (!UAccess::copyout(buf_uaddr + static_cast<size_t>(n) * sizeof(row),
                          &row, sizeof(row))) {
      return kerr_t<int>(KError::Fault);
    }
    n++;
  }
  return n;
}

KStatus Process::wait(uint32_t pid, int* status_out, int require_child) {
  Process* p = proc_find(pid);
  if (p == nullptr || p->state != PROC_ZOMBIE) {
    return kerr(KError::NotFound);
  }
  if (require_child && (current == nullptr || p->parent != current)) {
    return kerr(KError::Inval);
  }
  proc_reap(p, status_out);
  return kok();
}

uint32_t Process::wait_any(int* status_out, int require_child) {
  if (require_child) {
    if (current == nullptr) {
      return 0;
    }
    for (Process* p = current->children; p != nullptr; p = p->sibling) {
      if (p->state == PROC_ZOMBIE) {
        uint32_t pid = Ns::visible_pid(p);
        proc_reap(p, status_out);
        return pid;
      }
    }
    return 0;
  }

  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p != nullptr && p->state == PROC_ZOMBIE) {
      uint32_t pid = Ns::visible_pid(p);
      proc_reap(p, status_out);
      return pid;
    }
  }
  return 0;
}

namespace {

/* Report a stopped/continued child without reaping; 0 if nothing to report. */
uint32_t try_wait_job_event(Process* self, uint32_t pid, int options,
                            int* status_out) {
  const bool want_stop = (options & DAVEOS_WUNTRACED) != 0;
  const bool want_cont = (options & DAVEOS_WCONTINUED) != 0;
  if (!want_stop && !want_cont) {
    return 0;
  }
  for (Process* c = self->children; c != nullptr; c = c->sibling) {
    if (pid != 0 && c->id != pid) {
      continue;
    }
    /* Ptrace stops are reported via try_wait_ptrace_event. */
    if (c->ptrace_stop_ && c->tracer_ == self) {
      continue;
    }
    if (want_cont && c->cont_wait_pending_) {
      c->cont_wait_pending_ = false;
      if (status_out != nullptr) {
        *status_out = daveos_wait_continued();
      }
      return Ns::visible_pid(c);
    }
    if (want_stop && c->state == PROC_STOPPED && !c->stop_wait_reported_) {
      c->stop_wait_reported_ = true;
      if (status_out != nullptr) {
        *status_out = daveos_wait_stopped(c->stop_sig_);
      }
      return Ns::visible_pid(c);
    }
  }
  return 0;
}

/* Report a ptrace stop for a process we are tracing (parent or attach).
 * Unlike a job-control stop, a ptrace stop is visible to waitpid without
 * WUNTRACED. */
uint32_t try_wait_ptrace_event(Process* self, uint32_t pid, int options,
                               int* status_out) {
  (void)options;
  contract_assert(proc_table != nullptr);
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* c = (*proc_table)[i].get();
    if (c == nullptr || c->tracer_ != self) {
      continue;
    }
    if (pid != 0 && c->id != pid) {
      continue;
    }
    if (c->state == PROC_STOPPED && c->ptrace_stop_ &&
        !c->stop_wait_reported_) {
      c->stop_wait_reported_ = true;
      if (status_out != nullptr) {
        if (c->ptrace_event_ != 0) {
          *status_out = daveos_wait_ptrace_event(c->ptrace_event_);
        } else {
          *status_out = daveos_wait_stopped(c->stop_sig_);
        }
      }
      return Ns::visible_pid(c);
    }
  }
  return 0;
}

bool has_live_tracee(Process* self) {
  contract_assert(proc_table != nullptr);
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* c = (*proc_table)[i].get();
    if (c != nullptr && c->tracer_ == self &&
        (c->state == PROC_LIVE || c->state == PROC_STOPPED)) {
      return true;
    }
  }
  return false;
}

}  // namespace

KResult<int64_t> Process::waitpid_el0(uint32_t pid, uintptr_t status_uaddr,
                                      int options) {
  Process* self = current;
  if (self == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  constexpr int k_wait_opts =
      DAVEOS_WNOHANG | DAVEOS_WUNTRACED | DAVEOS_WCONTINUED | DAVEOS_WALL;
  if ((options & ~k_wait_opts) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const bool nohang = (options & DAVEOS_WNOHANG) != 0;

  auto copy_status = [&](int status) -> KStatus {
    if (status_uaddr != 0 &&
        !UAccess::copyout(status_uaddr, &status, sizeof(status))) {
      return kerr(KError::Fault);
    }
    return kok();
  };

  uint32_t wait_id = 0;
  bool attached = false;
  int traced_status = 0;
  if (uint32_t got = Ptrace::poll_wait(self, pid, traced_status, attached)) {
    if (!copy_status(traced_status)) return kerr_t<int64_t>(KError::Fault);
    return static_cast<int64_t>(got);
  }
  if (pid == 0) {
    int status = 0;
    uint32_t got = try_wait_ptrace_event(self, 0, options, &status);
    if (got == 0) {
      got = try_wait_job_event(self, 0, options, &status);
    }
    if (got == 0) {
      got = wait_any(&status, 1);
    }
    if (got != 0) {
      if (!copy_status(status)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(got);
    }
    if (!attached && !has_live_child(self) && !has_live_tracee(self)) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (nohang) {
      return static_cast<int64_t>(0);
    }
  } else if (attached) {
    if (nohang) return int64_t{0};
    // A worker is never a reapable child. Leaders use the same internal
    // wait key as ordinary child exit, even inside PID namespaces.
    wait_id = pid;
    if (pid <= DAVEOS_PID_CAP) {
      Process* leader = Ns::find_visible(pid);
      if (!leader) return kerr_t<int64_t>(KError::NotFound);
      wait_id = leader->id;
    }
  } else {
    Process* child = Ns::find_visible(pid);
    const bool is_child = child != nullptr && child->parent == self;
    const bool is_tracee = child != nullptr && child->tracer_ == self;
    if (child == nullptr || (!is_child && !is_tracee)) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    wait_id = child->id;
    int status = 0;
    if (try_wait_ptrace_event(self, child->id, options, &status) != 0) {
      if (!copy_status(status)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(Ns::visible_pid(child));
    }
    if (is_child &&
        try_wait_job_event(self, child->id, options, &status) != 0) {
      if (!copy_status(status)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(Ns::visible_pid(child));
    }
    if (child->state == PROC_ZOMBIE) {
      const uint32_t vis = Ns::visible_pid(child);
      if (is_child) {
        proc_reap(child, &status);
      } else {
        /* Tracer sees exit without reaping (real parent still owns the zombie). */
        status = child->exit_status;
        child->tracer_ = nullptr;
      }
      if (!copy_status(status)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(vis);
    }
    if (nohang) {
      return static_cast<int64_t>(0);
    }
  }

  {
    IrqSave lock;
    self->wait_pid = wait_id;
    self->wait_options = options;
    self->wait_status_uaddr = status_uaddr;
    self->wait_infop_uaddr = 0;
    self->wait_thread = scheduler.current;
    thread_arm_io_cancel(*scheduler.current, &cancel_proc_wait_io, self);
    scheduler.current->state = THREAD_WAITING;
  }
  return kerr_t<int64_t>(KError::IoBlock);
}

void Process::destroy(Process& process) {
  Process* p = &process;
  if (p == nullptr) {
    return;
  }
  if (current == p) {
    AddrSpace::activate_kernel();
    current = nullptr;
  }
  proc_orphan_children(p);
  proc_free_thread_resources(p);
  proc_free_dyn_objects(p);
  FileLock::drop_process(p);
  p->fds.clear();
  sysvipc_on_exit(p);
  Ns::drop(p);
  p->as.destroy();
  p->finish_vfork();
  children_remove(p->parent, p);
  p->parent = nullptr;
  proc_table_remove(p);
}

void Process::ptrace_finish_exit(Process* p) {
  if (p == nullptr) {
    return;
  }
  int status = p->ptrace_exit_code_;
  p->ptrace_exit_pending_ = false;
  p->ptrace_options_ &= ~DAVEOS_PTRACE_O_TRACEEXIT;
  p->tracer_ = nullptr;
  p->ptrace_options_ = 0;
  /* Re-enter exit without TRACEEXIT looping. */
  if (Process::current == p && scheduler.current != nullptr &&
      scheduler.current->proc == p) {
    p->do_exit(status);
    return;
  }
  /* Tracee is not current: synthesize a zombie like terminate_other.
   * SIGCHLD is sent after the process is a zombie so waitpid can reap it. */
  p->exit_status = status;
  subspace::Server::instance().on_process_exit(p->id);
  UThread::kill_others(p, nullptr);
  if (UThread::others_remain(p, nullptr)) {
    p->exiting_ = true;
    return;
  }
  p->complete_exit();
}

void Process::exit_with(int code) { do_exit(PROC_WAIT_EXITED(code)); }

void Process::exit_with_signal(int sig) { do_exit(PROC_WAIT_SIGNALED(sig)); }

void Process::do_exit(int status) {
  Process* p = this;
  Thread* t = scheduler.current;

  if (Ptrace::maybe_exit_event(p, status)) {
    if (t != nullptr) {
      t->state = THREAD_WAITING;
    }
    return;
  }
  /* Exit does not unwind the stack. Drop mutexes once this exit is final so
   * a filesystem lock held across a disk wait cannot outlive this thread.
   * A traced exit that will resume still owns whatever it held. */
  Mutex::release_thread(t);
  /* Clear tracer before becoming zombie so waits fall through to the parent. */
  p->tracer_ = nullptr;
  p->ptrace_options_ = 0;
  p->ptrace_exit_pending_ = false;

  /* Drop in-kernel Subspace publishers/subscribers owned by this process. */
  subspace::Server::instance().on_process_exit(p->id);

  /* Tear down sibling user threads before destroying the address space. */
  p->exit_status = status;
  Ptrace::thread_exit(t, status);
  UThread::kill_others(p, t);
  if (t != nullptr) {
    t->uflags |= THREAD_UF_EXIT_REQ;
    (void)thread_cancel_io(*t);
    UThread::free_user_resources(t);
  }
  proc_free_dyn_objects(p);
  /* CLONE_CHILD_CLEARTID on the exiting thread. The main thread reaches
   * here without the clear in thread_exit. */
  if (t != nullptr && t->clear_tid_uaddr != 0) {
    uint32_t zero = 0;
    if (UAccess::copyout(t->clear_tid_uaddr, &zero, sizeof(zero))) {
      (void)futex_wake(t->clear_tid_uaddr, 1, true);
    }
    t->clear_tid_uaddr = 0;
  }

  if (UThread::others_remain(p, t)) {
    /* A sibling is still running on another CPU. Leave the address space
     * and file table intact until that thread finishes on its own CPU. */
    p->exiting_ = true;
    p->exit_status = status;
    if (t != nullptr && t->state != THREAD_UNUSED) {
      t->state = THREAD_DEAD;
      t->uflags |= THREAD_UF_EXITED;
      if (p->live_threads > 0) {
        p->live_threads--;
      }
    }
    return;
  }

  p->complete_exit();
}

void Process::complete_exit() {
  Process* p = this;
  Thread* t = scheduler.current;
  Thread* joiner;
  /* SIGKILL of a stopped process tears it down without CONT. */
  if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return;
  }
  p->exiting_ = true;
  int status = p->exit_status;

  proc_orphan_children(p);
  p->sig_pending = 0;
  CgroupCtl::leave(p);
  FileLock::drop_process(p);
  /* fd close can block on disk. Stay LIVE until that finishes so a parent
   * cannot reap this process and free the blocked thread's kernel stack. */
  p->fds.clear();
  procfs.retire_fd_dirs(*p);
  sysvipc_on_exit(p);
  if (current == p) AddrSpace::activate_kernel();
  p->as.destroy();
  p->finish_exec_memory(true);
  p->leave_mm(p->mm_);
  p->live_threads = 0;

  joiner = p->joiner;
  p->joiner = nullptr;

  if (current == p) current = nullptr;

  p->state = PROC_ZOMBIE;
  p->exiting_ = false;
  if (p->parent == nullptr) {
    orphan_zombie_pending = true;
  }
  if (t != nullptr && t->proc == p && t->state != THREAD_UNUSED) {
    t->state = THREAD_DEAD;
    t->uflags |= THREAD_UF_EXITED;
  }

  uint32_t zpid = p->id;
  /* Save the death signal before a waiter can reap and free this process.
   * waitpid wakes with reap, so looking the child up afterwards drops the
   * signal whenever the parent is already blocked in wait. */
  uint32_t parent_id = 0;
  int exit_sig = 0;
  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    parent_id = p->parent->id;
    exit_sig = p->exit_signal_;
  }
  p->finish_vfork();
  /* Pidfd waiters may reap before waitpid; notify while still in the table. */
  PidFd::notify_process_exit(p, status);

  /* Deliver the exit signal while the child is a zombie and before reap.
   * A parent that sees the signal while the child is still live will
   * waitpid, find nothing, and never look again. */
  if (parent_id != 0 && exit_sig != 0) {
    if (Process* parent = Process::find(parent_id);
        parent != nullptr && parent->state == PROC_LIVE) {
      (void)Process::kill(parent_id, exit_sig);
    }
  }

  /* May free p when a parent waitpid/waitid is pending. */
  if (Process* still = Process::find(zpid); still != nullptr) {
    proc_wake_waiter(still);
  }

  if (joiner != nullptr) {
    scheduler.wake(*joiner);
  }
}

namespace {

void terminate_other(Process* p, int sig) {
  // A killed job/ptrace stop must enter the normal exit path. Otherwise
  // complete_exit rejects PROC_STOPPED and leaves a zero-thread process.
  if (p->state == PROC_STOPPED) p->state = PROC_LIVE;
  p->sig_pending = 0;
  p->exit_status = PROC_WAIT_SIGNALED(sig);
  if (p->state == PROC_STOPPED) {
    p->state = PROC_LIVE;
  }
  subspace::Server::instance().on_process_exit(p->id);
  UThread::kill_others(p, nullptr);
  if (UThread::others_remain(p, nullptr)) {
    p->exiting_ = true;
    return;
  }
  p->complete_exit();
}

/* Deschedule a non-current process (READY/SLEEPING → WAITING). */
void stop_other(Process* p, int sig) {
  if (Ptrace::is_traced(p)) {
    Ptrace::stop_for_tracer(p, sig, 0, 0);
    return;
  }
  mark_stopped(p, sig);
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t != scheduler.current) {
      if (t->io_cancel_on_stop) {
        int64_t partial = -1;
        if (thread_cancel_io(*t, &partial)) {
          IrqSave lock;
          t->io_cancelled = 1;
          t->io_cancel_partial = partial;
        }
      }
      scheduler.park(*t);
    }
  }
  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
    if (wake_wait_parent(p, daveos_wait_stopped(sig), DAVEOS_CLD_STOPPED)) {
      p->stop_wait_reported_ = true;
    }
  }
}

void cont_other(Process* p) {
  if (p->state != PROC_STOPPED) {
    return;
  }
  p->state = PROC_LIVE;
  p->sig_pending &= ~(daveos_sig_bit(DAVEOS_SIGSTOP) | daveos_sig_bit(DAVEOS_SIGTSTP) |
                      daveos_sig_bit(DAVEOS_SIGTTIN) | daveos_sig_bit(DAVEOS_SIGTTOU));
  p->cont_wait_pending_ = true;
  p->stop_sig_ = 0;
  p->stop_wait_reported_ = false;
  const uint32_t stop_bits =
      daveos_sig_bit(DAVEOS_SIGSTOP) | daveos_sig_bit(DAVEOS_SIGTSTP) |
      daveos_sig_bit(DAVEOS_SIGTTIN) | daveos_sig_bit(DAVEOS_SIGTTOU);
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    t->sig_pending &= ~stop_bits;
    if (t->state == THREAD_WAITING && t != scheduler.current) {
      scheduler.wake(*t);
    }
  }
  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
    if (wake_wait_parent(p, daveos_wait_continued(), DAVEOS_CLD_CONTINUED)) {
      p->cont_wait_pending_ = false;
    }
  }
}

bool signal_blocked(const Thread* t, int sig) {
  if (daveos_sig_uncatchable(sig)) {
    return false;
  }
  if (t == nullptr) {
    return false;
  }
  return (t->sig_mask & daveos_sig_bit(sig)) != 0;
}

/* Keep Process::sig_mask equal to the main thread's blocked set. */
void sync_process_mask(Process* p, Thread* t) {
  if (p != nullptr && t != nullptr && (t->uflags & THREAD_UF_MAIN) != 0) {
    p->sig_mask = t->sig_mask;
  }
}

void wake_one_for_signal(Thread* t) {
  if (t == nullptr || t == scheduler.current || t->waiting_mutex != nullptr) {
    return;
  }
  if (t->state == THREAD_SLEEPING || t->state == THREAD_WAITING) {
    scheduler.wake(*t);
  }
}

/* Wake threads that do not block |sig| so one of them can deliver it, plus any
 * thread parked in sigwait for |sig| (which blocks it on purpose). */
void wake_for_signal(Process* p, int sig) {
  if (p == nullptr || p->state == PROC_STOPPED) {
    return;
  }
  SignalFd::notify_process(p);
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (signal_blocked(t, sig) &&
        (t->sigwait_watch & daveos_sig_bit(sig)) == 0) {
      continue;
    }
    wake_one_for_signal(t);
  }
}

/* A thread running user code on another CPU will not notice |sig| until its
 * next trap. Kick that CPU so the interrupt return delivers it now, instead
 * of after the rest of this CPU's kernel section. */
void nudge_running(Process* p) {
  if (p == nullptr) {
    return;
  }
  const uint32_t self = this_cpu()->index;
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    const uint8_t on = t->on_cpu;
    if (on == 0) {
      continue;
    }
    const uint32_t cpu = static_cast<uint32_t>(on - 1u);
    if (cpu == self || cpu >= g_cpu_count || g_cpus[cpu].online == 0) {
      continue;
    }
    Intc::send_ipi(cpu, 0);
  }
}

uint64_t combined_pending(const Process* p, const Thread* t) {
  uint64_t bits = p != nullptr ? p->sig_pending : 0;
  if (t != nullptr) {
    bits |= t->sig_pending;
  }
  return bits;
}

void drop_pending(Process* p, Thread* t, uint64_t bit) {
  if (p != nullptr) {
    if (bit != 0) {
      /* Masks use bit (sig-1), so the signal number is one past the bit. */
      unsigned sig = static_cast<unsigned>(__builtin_ctzll(bit)) + 1u;
      if (sig < DAVEOS_NSIG) {
        p->clear_sig_queue(static_cast<int>(sig));
      } else {
        p->sig_pending &= ~bit;
      }
    }
  }
  if (t != nullptr) {
    t->sig_pending &= ~bit;
  }
}

}  // namespace

void Process::each_live(void (*fn)(Process* p)) {
  if (fn == nullptr || proc_table == nullptr) {
    return;
  }
  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p == nullptr) {
      continue;
    }
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      continue;
    }
    fn(p);
  }
}

void Process::signal_ctty(uint32_t rdev, int sig) {
  if (rdev == 0 || !daveos_sig_valid(sig) || proc_table == nullptr) {
    return;
  }
  /* Collect pids under the table lock, then kill outside it. */
  std::vector<uint32_t> pids;
  {
    IrqSave lock;
    for (size_t i = 0; i < proc_table->size(); i++) {
      Process* p = (*proc_table)[i].get();
      if (p == nullptr || p->state != PROC_LIVE) {
        continue;
      }
      if (p->ctty_rdev_ == rdev) {
        pids.push_back(p->id);
      }
    }
  }
  for (uint32_t pid : pids) {
    (void)Process::kill(pid, sig);
  }
}

/* POSIX kill permission: CAP_KILL in the target's user namespace, or the
 * caller's real/effective uid matches the target's real/saved uid. Kernel
 * callers (current == nullptr) are not gated here; user-originated kills
 * pass from_user so internal kernel kills keep working. */
bool Process::signal_permitted(Process* target) {
  Process* self = Process::current;
  if (self == nullptr || target == nullptr || self == target) {
    return true;
  }
  if (Ns::capable(target->ns_.user.get(), Ns::kCapKill)) {
    return true;
  }
  return self->uid() == target->uid() || self->uid() == target->suid() ||
         self->euid() == target->uid() || self->euid() == target->suid();
}

KStatus Process::kill(uint32_t pid, int sig, bool from_user) {
  /* sig 0: POSIX existence / permission check; no signal is queued. */
  if (sig != 0 && !daveos_sig_valid(sig)) {
    return kerr(KError::Inval);
  }
  Process* p = proc_find(pid);
  if (p == nullptr) {
    return kerr(KError::NotFound);
  }
  if (from_user && !signal_permitted(p)) {
    return kerr(KError::Perm);
  }

  /* SIGCONT may target a stopped process; everything else needs LIVE/STOPPED. */
  if (sig == DAVEOS_SIGCONT) {
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      return kerr(KError::NotFound);
    }
  } else if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return kerr(KError::NotFound);
  }

  if (sig == 0) {
    return kok();
  }

  if (sig == DAVEOS_SIGCONT) {
    cont_other(p);
    /* Fall through: may also run a CONT handler if installed. */
  }

  uint64_t handler = p->sig_handler[sig];

  /* Default job-control stop (and uncatchable SIGSTOP). */
  if (sig == DAVEOS_SIGSTOP ||
      (daveos_sig_default_stop(sig) && handler == DAVEOS_SIG_DFL)) {
    p->sig_pending |= daveos_sig_bit(sig);
    if (p != current) {
      stop_other(p, sig);
    }
    return kok();
  }

  if (sig != DAVEOS_SIGKILL &&
      (handler == DAVEOS_SIG_IGN ||
       (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)))) {
    return kok();
  }

  /* Default SIGCONT with no handler: continue only (already done). */
  if (sig == DAVEOS_SIGCONT && handler == DAVEOS_SIG_DFL) {
    return kok();
  }

  /* Realtime signals queue each instance; classic signals coalesce. */
  if (sig >= DAVEOS_SIGRTMIN) {
    if (!p->pend_queued(sig, 0)) {
      return kerr(KError::Again);
    }
  } else {
    p->pend_coalesced(sig);
  }
  wake_for_signal(p, sig);
  nudge_running(p);

  bool force_fatal =
      sig == DAVEOS_SIGKILL ||
      (handler == DAVEOS_SIG_DFL && !daveos_sig_default_ignore(sig) &&
       !daveos_sig_default_stop(sig) && sig != DAVEOS_SIGCONT);

  if (!force_fatal) {
    return kok();
  }

  if (p == current) {
    return kok();
  }

  /*
   * Prefer wake + deliver_signals on the target's resume (avoids tearing
   * down an address space from console IRQ). SIGKILL on a STOPPED process
   * never resumes without CONT, so tear it down here.
   */
  if (sig == DAVEOS_SIGKILL || p->state == PROC_STOPPED) {
    proc_orphan_children(p);
    // complete_exit sends the configured signal after publishing the zombie,
    // including when a remote sibling must first unwind its syscall.
    terminate_other(p, sig);
  }
  return kok();
}

KStatus Process::tkill(uint32_t tgid, uint32_t tid, int sig) {
  if (sig != 0 && !daveos_sig_valid(sig)) {
    return kerr(KError::Inval);
  }
  Process* p = Ns::find_visible(tgid);
  if (p == nullptr || (p->state != PROC_LIVE && p->state != PROC_STOPPED)) {
    return kerr(KError::NotFound);
  }
  Thread* t = p->find_thread(tid == tgid ? Ns::pid_in(p, p->ns_.pid.get()) : tid);
  if (t == nullptr || (t->uflags & THREAD_UF_EXITED) != 0) {
    return kerr(KError::NotFound);
  }
  if (!signal_permitted(p)) {
    return kerr(KError::Perm);
  }
  if (sig == 0) {
    return kok();
  }
  /* These names act on the whole process even when addressed to one tid. */
  if (sig == DAVEOS_SIGKILL || sig == DAVEOS_SIGSTOP || sig == DAVEOS_SIGCONT) {
    return kill(p->id, sig);
  }

  uint64_t handler = p->sig_handler[sig];
  if (handler == DAVEOS_SIG_IGN ||
      (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig))) {
    return kok();
  }

  /* Realtime signals queue each instance (process-wide queue); classic
   * thread-directed signals set the per-thread pending bit (coalesced). */
  if (sig >= DAVEOS_SIGRTMIN) {
    if (!p->pend_queued(sig, 0)) {
      return kerr(KError::Again);
    }
  } else {
    t->sig_pending |= daveos_sig_bit(sig);
  }
  if (p->state == PROC_LIVE &&
      (!signal_blocked(t, sig) ||
       (t->sigwait_watch & daveos_sig_bit(sig)) != 0)) {
    wake_one_for_signal(t);
  }
  return kok();
}

KStatus Process::tgsigqueue(uint32_t tgid, uint32_t tid, int sig, int32_t value) {
  if (!daveos_sig_valid(sig) || daveos_sig_uncatchable(sig)) {
    return kerr(KError::Inval);
  }
  Process* p = Ns::find_visible(tgid);
  if (p == nullptr || (p->state != PROC_LIVE && p->state != PROC_STOPPED)) {
    return kerr(KError::NotFound);
  }
  Thread* t = p->find_thread(tid == tgid ? Ns::pid_in(p, p->ns_.pid.get()) : tid);
  if (t == nullptr || (t->uflags & THREAD_UF_EXITED) != 0) {
    return kerr(KError::NotFound);
  }
  if (!signal_permitted(p)) {
    return kerr(KError::Perm);
  }
  uint64_t handler = p->sig_handler[sig];
  if (handler == DAVEOS_SIG_IGN ||
      (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig))) {
    return kok();
  }
  if (sig >= DAVEOS_SIGRTMIN) {
    if (!p->pend_queued(sig, value)) {
      return kerr(KError::Again);
    }
  } else {
    t->sig_pending |= daveos_sig_bit(sig);
  }
  if (p->state == PROC_LIVE &&
      (!signal_blocked(t, sig) ||
       (t->sigwait_watch & daveos_sig_bit(sig)) != 0)) {
    wake_one_for_signal(t);
  }
  return kok();
}

bool Process::has_actionable_signal() {
  IrqSave lock;
  Process* p = current;
  if (p == nullptr || scheduler.current == nullptr) {
    return false;
  }
  if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return false;
  }
  Thread* self = scheduler.current;
  uint64_t pending = combined_pending(p, self);
  if (pending == 0) {
    return false;
  }
  if ((pending & (daveos_sig_bit(DAVEOS_SIGKILL) |
                  daveos_sig_bit(DAVEOS_SIGSTOP))) != 0) {
    return true;
  }
  for (int sig = 1; sig < DAVEOS_NSIG; sig++) {
    uint64_t bit = daveos_sig_bit(sig);
    if ((pending & bit) == 0) {
      continue;
    }
    if (signal_blocked(self, sig)) {
      continue;
    }
    uint64_t h = p->sig_handler[sig];
    if (h == DAVEOS_SIG_IGN ||
        (h == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)) ||
        (h == DAVEOS_SIG_DFL && sig == DAVEOS_SIGCONT)) {
      drop_pending(p, self, bit);
      continue;
    }
    return true;
  }
  return false;
}

#if DAVEOS_CONFIG_BPF
void Process::seccomp_trap(TrapFrame& tf, uint16_t data) {
  /* Linux arm64 reports instruction_pointer(regs), i.e. the return PC
   * already advanced by SVC. A thread cannot issue another SVC until this
   * one returns through deliver_signals, even across a ptrace exit stop. */
  scheduler.current->sigsys = Thread::SeccompTrap{
      tf.elr, static_cast<int32_t>(tf.x[8]), data, true};
}
#endif

SigDeliver Process::deliver_signals(TrapFrame* tf, bool restartable,
                                    uint64_t orig_x0) {
  Process* p = current;
  if (p == nullptr || tf == nullptr || scheduler.current == nullptr) {
    return SigDeliver::None;
  }
  if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return SigDeliver::None;
  }
  Thread* self = scheduler.current;
  uint64_t pending = combined_pending(p, self);
#if DAVEOS_CONFIG_BPF
  const bool sync_sigsys = self->sigsys.pending &&
                           (pending & daveos_sig_bit(DAVEOS_SIGKILL)) == 0;
#else
  constexpr bool sync_sigsys = false;
#endif
  if (!sync_sigsys && !(pending & daveos_sig_bit(DAVEOS_SIGKILL)) &&
      Ptrace::stop_pending(self, tf)) return SigDeliver::Stopped;
  if (!sync_sigsys && pending == 0) {
    return SigDeliver::None;
  }
  int chosen = 0;
  uint64_t handler = DAVEOS_SIG_DFL;

  if (sync_sigsys) {
    /* Never return past the denied SVC behind an unrelated pending signal.
     * Blocked or ignored synchronous SIGSYS forces the fatal disposition. */
    chosen = DAVEOS_SIGSYS;
    if (!signal_blocked(self, chosen) &&
        daveos_sig_is_handler(p->sig_handler[chosen])) {
      handler = p->sig_handler[chosen];
    }
    restartable = false;
  } else if ((pending & daveos_sig_bit(DAVEOS_SIGKILL)) != 0) {
    chosen = DAVEOS_SIGKILL;
    handler = DAVEOS_SIG_DFL;
  } else if ((pending & daveos_sig_bit(DAVEOS_SIGSTOP)) != 0) {
    chosen = DAVEOS_SIGSTOP;
    handler = DAVEOS_SIG_DFL;
  } else {
    int sig = 1;
    while (sig < DAVEOS_NSIG) {
      uint64_t bit = daveos_sig_bit(sig);
      if ((pending & bit) != 0) {
        if (signal_blocked(self, sig)) {
          sig++;
          continue;
        }
        uint64_t h = p->sig_handler[sig];
        if (h == DAVEOS_SIG_IGN ||
            (h == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)) ||
            (h == DAVEOS_SIG_DFL && sig == DAVEOS_SIGCONT)) {
          drop_pending(p, self, bit);
          pending = combined_pending(p, self);
        } else {
          chosen = sig;
          handler = h;
          break;
        }
      }
      sig++;
    }
  }

  if (chosen == 0) {
    return SigDeliver::None;
  }

  int32_t taken_value = 0;
  if (!sync_sigsys && !p->take_one(self, chosen, &taken_value)) {
    return SigDeliver::None;
  }

  /* A tracer may suppress or reinject an asynchronous signal. Reinjection
   * uses process-wide pending bits, so it cannot carry a thread's synchronous
   * trap or its metadata. Keep that trap on this syscall return path. */
  if (!sync_sigsys && chosen != DAVEOS_SIGKILL && Ptrace::signal_stop(self, chosen)) {
    return SigDeliver::Stopped;
  }
  if (!sync_sigsys && chosen != DAVEOS_SIGKILL && Ptrace::is_traced(p)) {
    if (p->ptrace_injected_sig_ != chosen) {
      Ptrace::stop_for_tracer(p, chosen, 0, 0);
      return SigDeliver::Stopped;
    }
    p->ptrace_injected_sig_ = 0;
  }

  if (chosen == DAVEOS_SIGSTOP ||
      (daveos_sig_default_stop(chosen) && handler == DAVEOS_SIG_DFL)) {
    if (Ptrace::is_traced(p)) {
      Ptrace::stop_for_tracer(p, chosen, 0, 0);
    } else {
      mark_stopped(p, chosen);
      if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
        (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
        if (wake_wait_parent(p, daveos_wait_stopped(chosen),
                             DAVEOS_CLD_STOPPED)) {
          p->stop_wait_reported_ = true;
        }
      }
      scheduler.current->state = THREAD_WAITING;
    }
    return SigDeliver::Stopped;
  }

  /* SIG_IGN is discarded above while selecting; never treat it as fatal. */
  if (handler == DAVEOS_SIG_IGN) {
    return SigDeliver::None;
  }

  if (chosen == DAVEOS_SIGKILL ||
      (handler == DAVEOS_SIG_DFL && chosen != DAVEOS_SIGCONT &&
       !daveos_sig_default_stop(chosen))) {
    p->exit_with_signal(chosen);
    return SigDeliver::Exited;
  }

  /* Caught handler (or catchable CONT). */
  Thread* cur_thr = scheduler.current;
  uintptr_t interrupted_sp = cpu_get_user_sp();
  uint32_t sa_flags = p->sig_sa_flags[chosen];
  uint64_t sa_mask = p->sig_sa_mask[chosen];
  if ((sa_flags & DAVEOS_SA_RESETHAND) != 0) {
    p->sig_handler[chosen] = DAVEOS_SIG_DFL;
  }

  /*
   * SA_ONSTACK: deliver on the thread's alternate stack when registered and
   * we are not already running on it (nested signals stay on the alt stack).
   * uc_mcontext.sp still records the interrupted SP for sigreturn.
   */
  auto on_alt = [&](uintptr_t sp) -> bool {
    if (cur_thr->sig_ss_sp == 0 || cur_thr->sig_ss_size == 0 ||
        (cur_thr->sig_ss_flags & DAVEOS_SS_DISABLE) != 0) {
      return false;
    }
    return sp >= cur_thr->sig_ss_sp &&
           sp < cur_thr->sig_ss_sp + cur_thr->sig_ss_size;
  };
  uintptr_t delivery_sp = interrupted_sp;
  if ((sa_flags & DAVEOS_SA_ONSTACK) != 0 &&
      (cur_thr->sig_ss_flags & DAVEOS_SS_DISABLE) == 0 &&
      cur_thr->sig_ss_sp != 0 && cur_thr->sig_ss_size >= DAVEOS_MINSIGSTKSZ &&
      !on_alt(interrupted_sp)) {
    delivery_sp = cur_thr->sig_ss_sp + cur_thr->sig_ss_size;
  }

  delivery_sp &= ~static_cast<uintptr_t>(0xfu);
  if (delivery_sp < sizeof(SigFrame)) {
    p->exit_with_signal(chosen);
    return SigDeliver::Exited;
  }
  uintptr_t frame_usp = delivery_sp - sizeof(SigFrame);
  SigFrame frame{};
  DaveSiginfo& info = frame.info;
  DaveUcontext& uc = frame.uc;
  DaveMcontext& mc = uc.uc_mcontext;
  info.si_signo = chosen;
#if DAVEOS_CONFIG_BPF
  if (sync_sigsys) {
    info.si_errno = self->sigsys.data;
    info.si_code = DAVEOS_SYS_SECCOMP;
    info.si_call_addr = self->sigsys.call_addr;
    info.si_syscall = self->sigsys.syscall;
    info.si_arch = AUDIT_ARCH_AARCH64;
    self->sigsys.pending = false;
  }
#endif
  if (!sync_sigsys) {
    info.si_code = self->sig_fault_code;
    info.si_addr_or_pid = self->sig_fault_addr;
    mc.fault_address = self->sig_fault_addr;
    self->sig_fault_code = 0;
    self->sig_fault_addr = 0;
  }

  uint64_t saved_mask = self->sig_mask;
  if (self->sigsuspend_active) {
    saved_mask = self->sigsuspend_old;
    self->sigsuspend_active = false;
  }
  uc.uc_stack.ss_sp = cur_thr->sig_ss_sp;
  uc.uc_stack.ss_size = cur_thr->sig_ss_size;
  uc.uc_stack.ss_flags = static_cast<int32_t>(cur_thr->sig_ss_flags);
  if (on_alt(interrupted_sp)) {
    uc.uc_stack.ss_flags |= DAVEOS_SS_ONSTACK;
  }
  uc.uc_sigmask.bits[0] = saved_mask;
  memcpy(mc.regs, tf->x, sizeof(mc.regs));
  mc.sp = interrupted_sp;
  mc.pc = tf->elr;
  mc.pstate = tf->spsr;
  if (restartable && (sa_flags & DAVEOS_SA_RESTART) != 0 && mc.pc >= 4) {
    mc.regs[0] = orig_x0;
    mc.pc -= 4; /* re-execute the svc after sigreturn */
  }
  mc.fpsimd.magic = kFpsimdMagic;
  mc.fpsimd.size = sizeof(mc.fpsimd);
  mc.fpsimd.fpsr = static_cast<uint32_t>(tf->fpsr);
  mc.fpsimd.fpcr = static_cast<uint32_t>(tf->fpcr);
  memcpy(mc.fpsimd.vregs, tf->q, sizeof(tf->q));

  if (!UAccess::copyout(frame_usp, &frame, sizeof(frame))) {
    p->exit_with_signal(chosen);
    return SigDeliver::Exited;
  }

  if ((cur_thr->sig_ss_flags & DAVEOS_SS_AUTODISARM) != 0 &&
      (sa_flags & DAVEOS_SA_ONSTACK) != 0) {
    cur_thr->sig_ss_sp = 0;
    cur_thr->sig_ss_size = 0;
    cur_thr->sig_ss_flags = DAVEOS_SS_DISABLE;
  }

  uint64_t new_mask = self->sig_mask | sa_mask;
  if ((sa_flags & DAVEOS_SA_NODEFER) == 0) {
    new_mask |= daveos_sig_bit(chosen);
  }
  self->sig_mask = daveos_sig_mask_sanitize(new_mask);
  sync_process_mask(p, self);

  cpu_set_user_sp(frame_usp);
  scheduler.current->user_sp = frame_usp;

  /* Leave the interrupted thread's other registers (including x18) intact. */
  tf->x[0] = static_cast<uint64_t>(chosen);
  tf->x[1] = frame_usp;
  tf->x[2] = frame_usp + __builtin_offsetof(SigFrame, uc);
  tf->x[30] = vdso_rt_sigreturn_va();
  tf->elr = handler;
  trap_init_user(tf);
  return SigDeliver::Handled;
}

KStatus Process::sigaction(int sig, uintptr_t act_uaddr, uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || !daveos_sig_valid(sig) ||
      daveos_sig_uncatchable(sig)) {
    return kerr(KError::Inval);
  }

  if (old_uaddr != 0) {
    DaveSigaction old{};
    old.sa_handler = p->sig_handler[sig];
    old.sa_mask.bits[0] = p->sig_sa_mask[sig];
    old.sa_flags = static_cast<int32_t>(p->sig_sa_flags[sig]);
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (act_uaddr != 0) {
    DaveSigaction act{};
    if (!UAccess::copyin(&act, act_uaddr, sizeof(act))) {
      return kerr(KError::Fault);
    }
    p->sig_handler[sig] = act.sa_handler;
    p->sig_sa_mask[sig] = daveos_sig_mask_sanitize(act.sa_mask.bits[0]);
    p->sig_sa_flags[sig] = static_cast<uint32_t>(act.sa_flags);
  }
  return kok();
}

KStatus Process::sigreturn(TrapFrame& trap) {
  TrapFrame* tf = &trap;
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || scheduler.current == nullptr) {
    return kerr(KError::Inval);
  }

  uintptr_t frame_usp = cpu_get_user_sp();
  if ((frame_usp & 15u) != 0 || frame_usp > UINTPTR_MAX - sizeof(SigFrame)) {
    return kerr(KError::Inval);
  }
  DaveUcontext uc{};
  if (!UAccess::copyin(&uc, frame_usp + __builtin_offsetof(SigFrame, uc),
                       sizeof(uc))) {
    return kerr(KError::Fault);
  }
  const DaveMcontext& mc = uc.uc_mcontext;
  if (mc.fpsimd.magic != kFpsimdMagic || mc.fpsimd.size != sizeof(mc.fpsimd)) {
    return kerr(KError::Inval);
  }

  /* The handler can emulate a denied syscall by editing regs[0]. Restore
   * only user condition flags, never mode or interrupt masks from user SP. */
  memcpy(tf->x, mc.regs, sizeof(tf->x));
  tf->elr = mc.pc;
  tf->spsr = TRAP_SPSR_EL0T | (mc.pstate & UINT64_C(0xf0000000));
  memcpy(tf->q, mc.fpsimd.vregs, sizeof(tf->q));
  tf->fpsr = mc.fpsimd.fpsr;
  tf->fpcr = mc.fpsimd.fpcr;
  cpu_set_user_sp(mc.sp);
  Thread* self = scheduler.current;
  self->user_sp = mc.sp;
  self->sig_mask = daveos_sig_mask_sanitize(uc.uc_sigmask.bits[0]);
  sync_process_mask(p, self);

  /* In particular, re-arm an SS_AUTODISARM stack on handler return. */
  const DaveOsStack& ss = uc.uc_stack;
  if ((ss.ss_flags & DAVEOS_SS_DISABLE) != 0) {
    self->sig_ss_sp = 0;
    self->sig_ss_size = 0;
    self->sig_ss_flags = DAVEOS_SS_DISABLE;
  } else if (ss.ss_sp != 0 && ss.ss_size >= DAVEOS_MINSIGSTKSZ &&
             ss.ss_size <= UINTPTR_MAX - ss.ss_sp) {
    self->sig_ss_sp = ss.ss_sp;
    self->sig_ss_size = ss.ss_size;
    self->sig_ss_flags = static_cast<uint32_t>(ss.ss_flags) & DAVEOS_SS_AUTODISARM;
  }
  return kok();
}

KStatus Process::sigaltstack(uintptr_t ss_uaddr, uintptr_t old_uaddr) {
  Process* p = current;
  Thread* t = scheduler.current;
  if (p == nullptr || p->state != PROC_LIVE || t == nullptr) {
    return kerr(KError::Inval);
  }

  auto on_alt = [&](uintptr_t sp) -> bool {
    if (t->sig_ss_sp == 0 || t->sig_ss_size == 0 ||
        (t->sig_ss_flags & DAVEOS_SS_DISABLE) != 0) {
      return false;
    }
    return sp >= t->sig_ss_sp && sp < t->sig_ss_sp + t->sig_ss_size;
  };

  uintptr_t cur_sp = cpu_get_user_sp();
  bool currently_on = on_alt(cur_sp);

  if (old_uaddr != 0) {
    DaveOsStack old{};
    old.ss_sp = t->sig_ss_sp;
    old.ss_size = t->sig_ss_size;
    old.ss_flags = static_cast<int32_t>(t->sig_ss_flags);
    if (currently_on) {
      old.ss_flags |= DAVEOS_SS_ONSTACK;
    }
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (ss_uaddr == 0) {
    return kok();
  }
  if (currently_on) {
    /* Cannot replace the alternate stack while executing on it. */
    return kerr(KError::Inval);
  }

  DaveOsStack ss{};
  if (!UAccess::copyin(&ss, ss_uaddr, sizeof(ss))) {
    return kerr(KError::Fault);
  }
  if ((ss.ss_flags & ~(DAVEOS_SS_ONSTACK | DAVEOS_SS_DISABLE |
                       static_cast<int32_t>(DAVEOS_SS_AUTODISARM))) != 0) {
    return kerr(KError::Inval);
  }
  if ((ss.ss_flags & DAVEOS_SS_DISABLE) != 0) {
    t->sig_ss_sp = 0;
    t->sig_ss_size = 0;
    t->sig_ss_flags = DAVEOS_SS_DISABLE;
    return kok();
  }
  if (ss.ss_size < DAVEOS_MINSIGSTKSZ || ss.ss_sp == 0) {
    return kerr(KError::Inval);
  }
  t->sig_ss_sp = static_cast<uintptr_t>(ss.ss_sp);
  t->sig_ss_size = static_cast<size_t>(ss.ss_size);
  t->sig_ss_flags = static_cast<uint32_t>(ss.ss_flags) & DAVEOS_SS_AUTODISARM;
  return kok();
}

KStatus Process::sigprocmask(int how, uintptr_t set_uaddr,
                             uintptr_t old_uaddr) {
  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || self == nullptr || self->proc != p ||
      p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }

  uint64_t old = self->sig_mask;
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (set_uaddr == 0) {
    return kok();
  }

  uint64_t set = 0;
  if (!UAccess::copyin(&set, set_uaddr, sizeof(set))) {
    return kerr(KError::Fault);
  }
  set = daveos_sig_mask_sanitize(set);

  switch (how) {
    case DAVEOS_SIG_BLOCK:
      self->sig_mask = daveos_sig_mask_sanitize(self->sig_mask | set);
      break;
    case DAVEOS_SIG_UNBLOCK:
      self->sig_mask &= ~set;
      break;
    case DAVEOS_SIG_SETMASK:
      self->sig_mask = set;
      break;
    default:
      return kerr(KError::Inval);
  }
  sync_process_mask(p, self);
  return kok();
}

namespace {

uintptr_t page_align_up(uintptr_t value) {
  return (value + PAGE_SIZE - 1u) & ~(uintptr_t)(PAGE_SIZE - 1u);
}

/* True when no page in [va, va+len) is mapped or reserved by a VMA. */
bool range_unmapped(const AddrSpace& as, uintptr_t va, size_t len) {
  Pgtable::Leaf leaf;
  return as.find_hole(va, va + len, len) == va &&
         !Pgtable::next(as.root, &va, va + len, &leaf);
}

/* An inaccessible VMA reserves its entire span even without any PTEs. */
bool range_mapped(const Process& p, uintptr_t start, uintptr_t end) {
  for (uintptr_t a = start; a < end;) {
    uintptr_t next;
    if (p.as.prot_at(a, &next) == VMM_PAGE_NONE_EL0) {
      a = next;
      continue;
    }
    if (!p.as.mapped(a) && !p.private_file_at(a)) {
      return false;
    }
    a += PAGE_SIZE;
  }
  return true;
}

unsigned prot_to_flags(int prot) {
  if ((prot & ~(DAVEOS_PROT_READ | DAVEOS_PROT_WRITE | DAVEOS_PROT_EXEC)) != 0) {
    return 0; /* unknown protection bits */
  }
  if (prot == 0) {
    return VMM_PAGE_NONE_EL0; /* PROT_NONE */
  }
  if ((prot & DAVEOS_PROT_WRITE) != 0 && (prot & DAVEOS_PROT_EXEC) != 0) {
    if (kSafetyBuild) {
      return 0; /* refuse RWX; caller maps this to EPERM/EINVAL */
    }
    return VMM_PAGE_RWX_EL0;
  }
  if ((prot & DAVEOS_PROT_WRITE) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((prot & DAVEOS_PROT_EXEC) != 0) {
    return VMM_PAGE_RX_EL0;
  }
  if ((prot & DAVEOS_PROT_READ) != 0) {
    return VMM_PAGE_R_EL0;
  }
  return 0;
}

}  // namespace

KResult<int64_t> Process::brk(uintptr_t new_brk) {
  if (state != PROC_LIVE) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (new_brk == 0) {
    return static_cast<int64_t>(mm_->brk_cur);
  }
  /* Grow until a collision or the main-stack reservation; no fixed window. */
  if (new_brk < mm_->brk_start || new_brk > USER_STACK_LIMIT) {
    return kerr_t<int64_t>(KError::Inval);
  }

  uintptr_t old_page = page_align_up(mm_->brk_cur);
  uintptr_t new_page = page_align_up(new_brk);

  if (new_page > old_page) {
    if (!range_unmapped(as, old_page, new_page - old_page)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (kSafetyBuild) {
      uint64_t lim = rlimits[DAVEOS_RLIMIT_AS].soft;
      if (lim != DAVEOS_RLIM_INFINITY &&
          commit_bytes_ + (new_page - old_page) > lim) {
        return kerr_t<int64_t>(KError::Nomem);
      }
    }
    if (!memacct::charge_fits(new_page - old_page)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    if (!as.map_anon(old_page, new_page - old_page, VMM_PAGE_RW_EL0,
                     mm_->policy.lock_future, true, false)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    if (mm_->policy.lock_future) {
      size_t pages = (new_page - old_page) / PAGE_SIZE;
      uint64_t add = pages * PAGE_SIZE;
      uint64_t lim = rlimits[DAVEOS_RLIMIT_MEMLOCK].soft;
      if (lim != DAVEOS_RLIM_INFINITY && mm_->locked + add > lim) {
        as.forget_vma(old_page, new_page);
        as.unmap_range(old_page, new_page - old_page);
        return kerr_t<int64_t>(KError::Nomem);
      }
      mm_->locked += add;
    }
    if (auto st = account_new_charge(); !st) {
      as.forget_vma(old_page, new_page);
      as.unmap_range(old_page, new_page - old_page);
      return kerr_t<int64_t>(st.error());
    }
  } else if (new_page < old_page) {
    as.forget_vma(new_page, old_page);
    as.unmap_range(new_page, old_page - new_page);
    sync_commit_down();
  }

  mm_->brk_cur = new_brk;
  return static_cast<int64_t>(mm_->brk_cur);
}

uintptr_t Process::shared_vnode_base(const Vnode* vn) const {
  if (vn == nullptr) {
    return 0;
  }
  for (const SharedFileMap* m = mm_->shared_maps.get(); m != nullptr;
       m = m->next.get()) {
    if (m->vn.get() == vn && m->file_off == 0) {
      return m->start;
    }
  }
  return 0;
}

KResult<uintptr_t> Process::map_shared_vnode(Vnode* vn, size_t len) {
  if (state != PROC_LIVE || vn == nullptr || len == 0 || as.root == nullptr) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  if (uintptr_t have = shared_vnode_base(vn); have != 0) {
    return have;
  }
  size_t map_len = page_align_up(len);
  if (map_len == 0) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  if (auto st = vn->prepare_shared_pages(map_len); !st) {
    return kerr_t<uintptr_t>(st.error());
  }
  uintptr_t hint = page_align_up(mm_->mmap_next);
  if (hint < USER_MMAP_BASE) {
    hint = USER_MMAP_BASE;
  }
  uintptr_t va = as.find_hole(hint, USER_STACK_LIMIT, map_len);
  if (va == 0 && hint > USER_MMAP_BASE) {
    va = as.find_hole(USER_MMAP_BASE, hint, map_len);
  }
  if (va == 0) {
    return kerr_t<uintptr_t>(KError::Nomem);
  }
  const unsigned vflags = VMM_PAGE_RW_EL0;
  for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
    void* kpage = vn->shm_page(off / PAGE_SIZE);
    if (kpage == nullptr) {
      as.unmap_range(va, off);
      return kerr_t<uintptr_t>(KError::Nomem);
    }
    pmm.ref(kpage);
    uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
    if (auto st = as.map_page(va + off, pa, vflags, VMM_MARK_SHARED); !st) {
      pmm.unref(kpage);
      as.unmap_range(va, off);
      return kerr_t<uintptr_t>(st.error());
    }
  }
  if (auto st = as.note_vma(va, va + map_len, vflags, true); !st) {
    as.unmap_range(va, map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (auto st = remember_shared_file(va, va + map_len, 0, vn); !st) {
    as.forget_vma(va, va + map_len);
    as.unmap_range(va, map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (auto st = account_new_charge(); !st) {
    drop_mapping(va, va + map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (va + map_len > mm_->mmap_next) {
    mm_->mmap_next = va + map_len;
  }
  return va;
}

KResult<uintptr_t> Process::map_shm_vnode(Vnode* vn, uintptr_t addr, size_t len,
                                          int prot, bool fixed, bool remap) {
  if (state != PROC_LIVE || vn == nullptr || len == 0 || as.root == nullptr) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  size_t map_len = page_align_up(len);
  if (map_len == 0) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  unsigned vflags = prot_to_flags(prot);
  if (vflags == 0) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  if (auto st = vn->prepare_shared_pages(map_len); !st) {
    return kerr_t<uintptr_t>(st.error());
  }
  auto in_user_map = [&](uintptr_t a, size_t n) -> bool {
    return a >= USER_VA_MIN && a + n >= a && a + n <= USER_STACK_LIMIT;
  };
  uintptr_t va = 0;
  if (fixed) {
    if (addr == 0 || (addr & (PAGE_SIZE - 1u)) != 0 ||
        !in_user_map(addr, map_len)) {
      return kerr_t<uintptr_t>(KError::Inval);
    }
    if (!range_unmapped(as, addr, map_len)) {
      if (!remap) {
        return kerr_t<uintptr_t>(KError::Exist);
      }
      drop_mapping(addr, addr + map_len);
    }
    va = addr;
  } else {
    uintptr_t hint = page_align_up(mm_->mmap_next);
    if (hint < USER_MMAP_BASE) {
      hint = USER_MMAP_BASE;
    }
    va = as.find_hole(hint, USER_STACK_LIMIT, map_len);
    if (va == 0 && hint > USER_MMAP_BASE) {
      va = as.find_hole(USER_MMAP_BASE, hint, map_len);
    }
    if (va == 0) {
      return kerr_t<uintptr_t>(KError::Nomem);
    }
  }
  for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
    void* kpage = vn->shm_page(off / PAGE_SIZE);
    if (kpage == nullptr) {
      as.unmap_range(va, off);
      return kerr_t<uintptr_t>(KError::Nomem);
    }
    pmm.ref(kpage);
    uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
    if (auto st = as.map_page(va + off, pa, vflags, VMM_MARK_SHARED); !st) {
      pmm.unref(kpage);
      as.unmap_range(va, off);
      return kerr_t<uintptr_t>(st.error());
    }
  }
  if (auto st = as.note_vma(va, va + map_len, vflags, true); !st) {
    as.unmap_range(va, map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (auto st = remember_shared_file(va, va + map_len, 0, vn,
                                     vmm_prot_wants_write(vflags));
      !st) {
    as.forget_vma(va, va + map_len);
    as.unmap_range(va, map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (auto st = account_new_charge(); !st) {
    drop_mapping(va, va + map_len);
    return kerr_t<uintptr_t>(st.error());
  }
  if (va + map_len > mm_->mmap_next) {
    mm_->mmap_next = va + map_len;
  }
  return va;
}

KResult<int64_t> Process::mmap(uintptr_t addr, size_t len, int prot, int flags,
                               int fd, int64_t offset) {
  if (state != PROC_LIVE || len == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  const bool anon = (flags & DAVEOS_MAP_ANONYMOUS) != 0;
  const bool shared = (flags & DAVEOS_MAP_SHARED) != 0;
  const bool priv = (flags & DAVEOS_MAP_PRIVATE) != 0;
  const bool populate = (flags & DAVEOS_MAP_POPULATE) != 0;
  /* MAP_NORESERVE skips the commit charge. There is no swap; the limit is RAM. */
  const bool noreserve = (flags & DAVEOS_MAP_NORESERVE) != 0;
  if (shared && priv) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!anon) {
    if (!shared && !priv) {
      return kerr_t<int64_t>(KError::Inval); /* need exactly one of SHARED/PRIVATE */
    }
    if (fd < 0 || offset < 0 ||
        (static_cast<uint64_t>(offset) & (PAGE_SIZE - 1u)) != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
  }

  size_t map_len = page_align_up(len);
  unsigned vflags = prot_to_flags(prot);
  if (map_len == 0 || vflags == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kSafetyBuild) {
    uint64_t lim = rlimits[DAVEOS_RLIMIT_AS].soft;
    if (lim != DAVEOS_RLIM_INFINITY && commit_bytes_ + map_len > lim) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  }

  KRefPtr<File> backing;
  Vnode* file_vn = nullptr;
  PmemBuf* pmem = nullptr;
  bool backing_writable = false;
  bool pmem_may_write = false;
  if (!anon) {
    backing = fds.file_ref(fd);
    File* f = backing.get();
    if (f == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    backing_writable =
        (f->status_flags() & VFS_O_ACCMODE) != VFS_O_RDONLY;
    pmem_may_write = backing_writable;
    file_vn = f->vnode();
    if (file_vn != nullptr && file_vn->kind() == VnodeKind::Reg) {
      /* A MAP_SHARED write mapping needs a writable descriptor. */
      if (shared && vmm_prot_wants_write(vflags) && !backing_writable) {
        return kerr_t<int64_t>(KError::Acces);
      }
      /* Regular file / shm path below. */
    } else if ((pmem = f->pmem()) != nullptr) {
      if (!shared || priv) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (pmem->is_dmabuf()) {
        const int acc = f->status_flags() & VFS_O_ACCMODE;
        const bool can_read = acc != VFS_O_WRONLY;
        const bool can_write = acc == VFS_O_WRONLY || acc == VFS_O_RDWR;
        const bool wants_read = vflags == VMM_PAGE_R_EL0 ||
                                vflags == VMM_PAGE_RW_EL0 ||
                                vflags == VMM_PAGE_RX_EL0 ||
                                vflags == VMM_PAGE_RWX_EL0;
        if ((vmm_prot_wants_write(vflags) && !can_write) ||
            (wants_read && !can_read)) {
          return kerr_t<int64_t>(KError::Acces);
        }
      }
    } else {
      if (kSafetyBuild && f->device() != nullptr) {
        return kerr_t<int64_t>(KError::Perm);
      }
      return kerr_t<int64_t>(KError::Inval);
    }
  }

  uintptr_t va;
  bool from_allocator = false;
  const bool noreplace = (flags & DAVEOS_MAP_FIXED_NOREPLACE) != 0;
  auto in_user_map = [&](uintptr_t a, size_t n) -> bool {
    return a >= USER_VA_MIN && a + n >= a && a + n <= USER_STACK_LIMIT;
  };
  const bool fixed = (flags & DAVEOS_MAP_FIXED) != 0;
  if ((fixed || noreplace) &&
      (addr == 0 || (addr & (PAGE_SIZE - 1u)) || !in_user_map(addr, map_len))) {
    return kerr_t<int64_t>(KError::Inval);
  }

  // Inode and page reads can sleep. Keep the original file alive across
  // close/dup2, and finish the I/O before choosing (or replacing) a range.
  // Otherwise another thread can claim the same hole, even without PTEs
  // when it creates a lazy private mapping or a PROT_NONE reservation.
  if (shared && !anon && !pmem && !file_vn->is_secret()) {
    if (vmm_prot_wants_write(vflags) && file_vn->denies_shared_write()) {
      return kerr_t<int64_t>(KError::Perm);
    }
    if (map_len > USER_STACK_LIMIT - USER_VA_MIN) return kerr_t<int64_t>(KError::Nomem);
    // Reject a known collision without allocating a cache for a failed
    // request. The check below must still run after any blocking I/O.
    if (noreplace && !fixed && !range_unmapped(as, addr, map_len)) {
      return kerr_t<int64_t>(KError::Exist);
    }
    const size_t file_base = static_cast<size_t>(offset);
    if (map_len > SIZE_MAX - file_base) return kerr_t<int64_t>(KError::Inval);
    if (auto st = file_vn->prepare_shared_pages(file_base + map_len); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }

  if (fixed) {
    va = addr;
    trim_shared_maps(va, va + map_len);
    trim_private_maps(va, va + map_len);
    as.forget_vma(va, va + map_len);
    as.unmap_range(va, map_len);
    sync_commit_down();
    sysvipc_note_unmap(this, va, va + map_len);
  } else if (noreplace) {
    /* Exact address, but never over an existing mapping. */
    if (!range_unmapped(as, addr, map_len)) {
      return kerr_t<int64_t>(KError::Exist);
    }
    va = addr;
  } else {
    /* A page-aligned hint below the stack is used when that range is free. */
    if (addr != 0 && (addr & (PAGE_SIZE - 1u)) == 0 &&
        in_user_map(addr, map_len) && range_unmapped(as, addr, map_len)) {
      va = addr;
    } else {
      uintptr_t hint = page_align_up(mm_->mmap_next);
      if (hint < USER_MMAP_BASE) {
        hint = USER_MMAP_BASE;
      }
      va = as.find_hole(hint, USER_STACK_LIMIT, map_len);
      if (va == 0 && hint > USER_MMAP_BASE) {
        va = as.find_hole(USER_MMAP_BASE, hint, map_len);
      }
      if (va == 0) {
        return kerr_t<int64_t>(KError::Nomem);
      }
      from_allocator = true;
    }
  }

  /* Refuse before installing pages so a failed charge cannot pin the zero page. */
  if (!shared && !noreserve && vmm_prot_wants_write(vflags) && (anon || priv)) {
    if (!memacct::charge_fits(map_len)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  }

  if (anon && shared) {
    /* MAP_SHARED|MAP_ANONYMOUS: one set of frames, visible across fork. */
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      auto page = pmm.alloc(PageUse::User);
      if (!page) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      FramePin zpin(*page);
      if (zpin.get() == nullptr) {
        pmm.free(*page);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Fault);
      }
      memset(zpin.get(), 0, PAGE_SIZE);
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
      if (auto st = as.map_page(va + off, pa, vflags, VMM_MARK_SHARED); !st) {
        pmm.free(*page);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
    if (auto st = as.note_vma(va, va + map_len, vflags, true); !st) {
      as.unmap_range(va, map_len);
      return kerr_t<int64_t>(st.error());
    }
  } else if (anon) {
    if (!as.map_anon(va, map_len, vflags, mm_->policy.lock_future, true,
                     noreserve)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    /* Private anonymous pages are demand-zero. MAP_POPULATE allocates them now. */
    if (populate && vmm_prot_wants_write(vflags) && !mm_->policy.lock_future) {
      if (auto st = as.prefault_writable(va, map_len); !st) {
        as.forget_vma(va, va + map_len);
        as.unmap_range(va, map_len);
        return kerr_t<int64_t>(st.error());
      }
    }
    if (mm_->policy.lock_future && vmm_prot_wants_write(vflags)) {
      size_t pages = map_len / PAGE_SIZE;
      uint64_t add = pages * PAGE_SIZE;
      uint64_t lim = rlimits[DAVEOS_RLIMIT_MEMLOCK].soft;
      if (lim != DAVEOS_RLIM_INFINITY && mm_->locked + add > lim) {
        as.forget_vma(va, va + map_len);
        as.unmap_range(va, map_len);
        return kerr_t<int64_t>(KError::Nomem);
      }
      mm_->locked += add;
    }
  } else if (pmem != nullptr) {
    size_t file_base = static_cast<size_t>(offset);
    if (file_base > pmem->size() || map_len > pmem->size() - file_base) {
      return kerr_t<int64_t>(KError::Inval);
    }
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      size_t page_i = (file_base + off) / PAGE_SIZE;
      void* kpage = pmem->page_at(page_i);
      if (kpage == nullptr) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      pmm.ref(kpage);
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
      if (auto st = as.map_page(va + off, pa, vflags, VMM_MARK_SHARED); !st) {
        pmm.unref(kpage);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
    if (auto st = as.note_vma(va, va + map_len, vflags, true); !st) {
      as.unmap_range(va, map_len);
      return kerr_t<int64_t>(st.error());
    }
    if (auto st = remember_shared_file(va, va + map_len, file_base, nullptr,
                                       pmem_may_write);
        !st) {
      as.forget_vma(va, va + map_len);
      as.unmap_range(va, map_len);
      return kerr_t<int64_t>(st.error());
    }
  } else if (file_vn->is_secret()) {
    if (!shared) {
      return kerr_t<int64_t>(KError::Inval);
    }
    size_t file_base = static_cast<size_t>(offset);
    if (file_vn->size() == 0 || file_base >= file_vn->size()) {
      return kerr_t<int64_t>(KError::Inval);
    }
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      size_t page_i = (file_base + off) / PAGE_SIZE;
      void* kpage = file_vn->shm_page(page_i);
      if (kpage == nullptr) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Inval);
      }
      uintptr_t spa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
      if (!directmap.is_hidden(spa)) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      pmm.ref(kpage);
      if (auto st = as.map_page(va + off, spa, vflags, VMM_MARK_SHARED); !st) {
        pmm.unref(kpage);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
  } else if (shared) {
    size_t file_base = static_cast<size_t>(offset);
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      size_t page_i = (file_base + off) / PAGE_SIZE;
      void* kpage = file_vn->shm_page(page_i);
      if (kpage == nullptr) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      pmm.ref(kpage);
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
      if (auto st = as.map_page(va + off, pa, vflags, VMM_MARK_SHARED); !st) {
        pmm.unref(kpage);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
  } else if (auto st = remember_private_file(va, va + map_len,
                                            static_cast<size_t>(offset),
                                            file_vn);
             !st) {
    /* Pages stay unmapped until a fault reads the file. */
    return kerr_t<int64_t>(st.error());
  }

  if (!anon && pmem == nullptr) {
    /* Private file maps are accounted; shared file maps are not. */
    if (auto st = as.note_vma(va, va + map_len, vflags, shared, !shared,
                              noreserve);
        !st) {
      trim_private_maps(va, va + map_len);
      as.unmap_range(va, map_len);
      return kerr_t<int64_t>(st.error());
    }
    if (shared) {
      if (auto st = remember_shared_file(va, va + map_len,
                                         static_cast<size_t>(offset), file_vn,
                                         backing_writable);
          !st) {
        as.forget_vma(va, va + map_len);
        as.unmap_range(va, map_len);
        return kerr_t<int64_t>(st.error());
      }
    }
  }

  if (auto st = account_new_charge(); !st) {
    drop_mapping(va, va + map_len);
    return kerr_t<int64_t>(st.error());
  }

  /* Fault the file in now when asked, or when future pages must be locked. */
  if (!anon && !shared &&
      (populate || (mm_->policy.lock_future && vmm_prot_wants_write(vflags)))) {
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      if (auto st = ensure_file_page(va + off, vmm_prot_wants_write(vflags));
          !st) {
        drop_mapping(va, va + map_len);
        return kerr_t<int64_t>(st.error());
      }
    }
    if (mm_->policy.lock_future && vmm_prot_wants_write(vflags)) {
      size_t newly = 0;
      for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
        if (as.lock_fresh_page(va + off)) {
          newly++;
        }
      }
      uint64_t add = newly * PAGE_SIZE;
      uint64_t lim = rlimits[DAVEOS_RLIMIT_MEMLOCK].soft;
      if (lim != DAVEOS_RLIM_INFINITY && mm_->locked + add > lim) {
        drop_mapping(va, va + map_len);
        return kerr_t<int64_t>(KError::Nomem);
      }
      mm_->locked += add;
    }
  }

  if (from_allocator) {
    mm_->mmap_next = va + map_len;
  }
  return static_cast<int64_t>(va);
}

KStatus Process::munmap(uintptr_t addr, size_t len) {
  if (state != PROC_LIVE || len == 0) {
    return kerr(KError::Inval);
  }
  if ((addr & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  size_t map_len = page_align_up(len);
  if (map_len == 0 || addr + map_len < addr || addr + map_len > USER_VA_MAX) {
    return kerr(KError::Inval);
  }
  drop_mapping(addr, addr + map_len);
  return kok();
}

KStatus Process::mprotect(uintptr_t addr, size_t len, int prot) {
  if (state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if ((addr & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  /* Linux: a zero length is a successful no-op once addr is page-aligned. */
  if (len == 0) {
    return kok();
  }
  unsigned vflags = prot_to_flags(prot);
  if (vflags == 0) {
    return kerr(KError::Inval);
  }
  size_t map_len = page_align_up(len);
  if (addr + map_len < addr || addr < USER_VA_MIN ||
      addr + map_len > USER_VA_MAX) {
    return kerr(KError::Inval);
  }
  if (!range_mapped(*this, addr, addr + map_len)) {
    return kerr(KError::Nomem);
  }
  if (vmm_prot_wants_write(vflags)) {
    for (SharedFileMap* m = mm_->shared_maps.get(); m != nullptr; m = m->next.get()) {
      if (m->end <= addr || m->start >= addr + map_len) {
        continue;
      }
      if (!m->may_write) {
        return kerr(KError::Perm);
      }
      if (m->vn && m->vn->denies_shared_write()) {
        return kerr(KError::Perm);
      }
    }
  }
  /* Reserve writable memory before changing any PTEs. Sparse reservations
   * may need new page tables, so even a validated range can fail partway. */
  const int64_t delta = as.commit_delta(addr, addr + map_len, vflags);
  if (delta > 0) {
    const size_t add = static_cast<size_t>(delta);
    if (!CgroupCtl::mem_allows(mm_->owner, add) || !memacct::try_charge(add)) {
      return kerr(KError::Nomem);
    }
    mm_->owner->commit_bytes_ += add;
    CgroupCtl::mem_delta(mm_->owner, delta);
  }
  KStatus status = kok();
  uintptr_t a = addr;
  while (a < addr + map_len) {
    uintptr_t next;
    if (vflags == VMM_PAGE_NONE_EL0 && as.prot_at(a, &next) == vflags) {
      a = next < addr + map_len ? next : addr + map_len;
      continue;
    }
    if (!as.mapped(a)) {
      if (!private_file_at(a)) {
        status = as.map_zero_page(a, vflags);
      }
    } else {
      status = as.protect_page(a, vflags);
    }
    if (!status) {
      break;
    }
    a += PAGE_SIZE;
  }
  /* Only the successfully changed prefix counts, even on ENOMEM. */
  if (a > addr) {
    as.change_vma_prot(addr, a, vflags);
  }
  if (!status || delta < 0) {
    sync_commit_down();
  }
  return status;
}

KStatus Process::msync(uintptr_t addr, size_t len, int flags) {
  if (state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (len == 0) {
    return kok();
  }
  if ((addr & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  const int mode = flags & (DAVEOS_MS_ASYNC | DAVEOS_MS_SYNC);
  if (mode == 0 || mode == (DAVEOS_MS_ASYNC | DAVEOS_MS_SYNC)) {
    return kerr(KError::Inval);
  }
  if ((flags & ~(DAVEOS_MS_ASYNC | DAVEOS_MS_SYNC | DAVEOS_MS_INVALIDATE)) != 0) {
    return kerr(KError::Inval);
  }
  size_t map_len = page_align_up(len);
  if (addr + map_len < addr) {
    return kerr(KError::Inval);
  }
  if (!range_mapped(*this, addr, addr + map_len)) {
    return kerr(KError::Nomem);
  }
  std::vector<KRefPtr<Vnode>> vns;
  for (SharedFileMap* m = mm_->shared_maps.get(); m != nullptr; m = m->next.get()) {
    if (m->end <= addr || m->start >= addr + map_len || !m->vn) {
      continue;
    }
    vns.push_back(m->vn);
  }
  for (auto& vn : vns) {
    if (auto st = vn->sync_shared_pages(); !st) {
      return st;
    }
    if (vn->fs() != nullptr) {
      if (auto st = vn->fs()->sync(); !st) {
        return st;
      }
    }
  }
  return kok();
}

KResult<uint8_t> Process::page_in_core(uintptr_t va) const {
  if (state != PROC_LIVE) {
    return kerr_t<uint8_t>(KError::Inval);
  }
  if (va < USER_VA_MIN || va >= USER_VA_MAX) {
    return kerr_t<uint8_t>(KError::Nomem);
  }
  if (as.mapped(va)) {
    return static_cast<uint8_t>(as.resident(va) ? 1 : 0);
  }
  if (private_file_at(va) || as.prot_at(va) == VMM_PAGE_NONE_EL0) {
    return uint8_t{0};
  }
  return kerr_t<uint8_t>(KError::Nomem);
}

KStatus Process::madvise(uintptr_t addr, size_t len, int advice) {
  if (state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (advice < DAVEOS_MADV_NORMAL || advice > DAVEOS_MADV_DONTNEED) {
    return kerr(KError::Inval);
  }
  if (len == 0) {
    return kok();
  }
  uintptr_t start = addr & ~(PAGE_SIZE - 1u);
  uintptr_t end = page_align_up(addr + len);
  if (end < start || start < USER_VA_MIN || end > USER_VA_MAX) {
    return kerr(KError::Inval);
  }
  if (!range_mapped(*this, start, end)) {
    return kerr(KError::Nomem);
  }
  /* NORMAL, RANDOM, and SEQUENTIAL are hints. There is no readahead. */
  if (advice == DAVEOS_MADV_WILLNEED) {
    for (uintptr_t a = start; a < end;) {
      uintptr_t next;
      if (as.prot_at(a, &next) == VMM_PAGE_NONE_EL0) {
        a = next;
        continue;
      }
      if (private_file_at(a)) {
        /* record_touch=false: prefault must not enlarge the touchmap.
         * clip_end keeps the fill inside this WILLNEED run. */
        if (auto st = ensure_file_page(a, false, false, false, end); !st) {
          return st;
        }
      } else if (as.mapped(a) && vmm_prot_wants_write(as.prot_at(a))) {
        if (auto st = as.prefault_writable(a, PAGE_SIZE); !st) {
          return st;
        }
      }
      a += PAGE_SIZE;
    }
    return kok();
  }
  if (advice == DAVEOS_MADV_DONTNEED) {
    Pgtable::Leaf leaf;
    for (uintptr_t a = start; Pgtable::next(as.root, &a, end, &leaf); a += PAGE_SIZE) {
      if (private_file_at(a)) {
        /* Drop the private copy. The next fault reads the file again. */
        as.unmap_page(a);
      } else {
        if (auto st = as.discard_private(a, PAGE_SIZE); !st) {
          return st;
        }
      }
    }
    return kok();
  }
  return kok();
}

namespace {

uintptr_t page_floor(uintptr_t a) { return a & ~(PAGE_SIZE - 1u); }

KStatus charge_locked(Process* p, size_t newly) {
  if (newly == 0) {
    return kok();
  }
  uint64_t add = newly * PAGE_SIZE;
  uint64_t lim = p->rlimits[DAVEOS_RLIMIT_MEMLOCK].soft;
  if (lim != DAVEOS_RLIM_INFINITY && p->mm_->locked + add > lim) {
    return kerr(KError::Nomem);
  }
  p->mm_->locked += add;
  return kok();
}

}  // namespace

KStatus Process::note_onfault_lock(uintptr_t va) {
  if (!mm_->policy.lock_on_fault) {
    return kok();
  }
  if (!as.lock_fresh_page(va)) {
    return kok();
  }
  if (auto st = charge_locked(this, 1); !st) {
    size_t dropped = 0;
    (void)as.unlock_range(va, PAGE_SIZE, &dropped);
    return st;
  }
  return kok();
}

KStatus Process::mlock(uintptr_t addr, size_t len) {
  if (state != PROC_LIVE || len == 0) {
    return kerr(KError::Inval);
  }
  uintptr_t start = page_floor(addr);
  uintptr_t end = page_align_up(addr + len);
  if (end < start) {
    return kerr(KError::Inval);
  }
  if (auto st = prefault_files(start, end); !st) {
    return st;
  }
  size_t newly = 0;
  if (auto st = as.lock_range(start, end - start, &newly); !st) {
    return st;
  }
  return charge_locked(this, newly);
}

KStatus Process::munlock(uintptr_t addr, size_t len) {
  if (state != PROC_LIVE || len == 0) {
    return kerr(KError::Inval);
  }
  uintptr_t start = page_floor(addr);
  uintptr_t end = page_align_up(addr + len);
  if (end < start) {
    return kerr(KError::Inval);
  }
  size_t unlocked = 0;
  if (auto st = as.unlock_range(start, end - start, &unlocked); !st) {
    return st;
  }
  uint64_t sub = unlocked * PAGE_SIZE;
  if (mm_->locked >= sub) {
    mm_->locked -= sub;
  } else {
    mm_->locked = 0;
  }
  return kok();
}

KStatus Process::mlockall(int flags) {
  if (state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (flags == 0 ||
      (flags & ~(DAVEOS_MCL_CURRENT | DAVEOS_MCL_FUTURE | DAVEOS_MCL_ONFAULT)) !=
          0) {
    return kerr(KError::Inval);
  }
  /* MCL_ONFAULT alone is meaningless without CURRENT/FUTURE. */
  if ((flags & (DAVEOS_MCL_CURRENT | DAVEOS_MCL_FUTURE)) == 0) {
    return kerr(KError::Inval);
  }

  if ((flags & DAVEOS_MCL_FUTURE) != 0) {
    if ((flags & DAVEOS_MCL_ONFAULT) != 0) {
      /* Lock when the page is faulted in. Leave the demand path on. */
      mm_->policy.lock_on_fault = true;
      mm_->policy.lock_future = false;
    } else {
      mm_->policy.lock_future = true;
      mm_->policy.lock_on_fault = false;
    }
  }

  if ((flags & DAVEOS_MCL_CURRENT) != 0) {
    const bool onfault = (flags & DAVEOS_MCL_ONFAULT) != 0;
    if (!onfault) {
      if (auto st = prefault_files(USER_VA_MIN, USER_ELF_END, true); !st) {
        return st;
      }
      size_t newly = 0;
      if (auto st = as.lock_all_mapped(&newly); !st) {
        return st;
      }
      if (auto st = charge_locked(this, newly); !st) {
        return st;
      }
      /* Prefault the growable stack so RT work never stack-faults. */
      size_t stack_bytes = static_cast<size_t>(rlimits[DAVEOS_RLIMIT_STACK].soft);
      if (stack_bytes == 0 || stack_bytes == static_cast<size_t>(DAVEOS_RLIM_INFINITY)) {
        stack_bytes = USER_STACK_MAX;
      }
      size_t stack_new = 0;
      if (auto st = as.commit_stack(stack_bytes, &stack_new); !st) {
        return st;
      }
      if (auto st = charge_locked(this, stack_new); !st) {
        return st;
      }
      /* After a full CURRENT lock, demand stack growth and COW are off. */
      mm_->policy.allow_stack_grow = false;
      mm_->policy.allow_cow = false;
    } else {
      /* Lock frames the process already owns. Leave demand faults on. */
      size_t newly = 0;
      if (auto st = as.lock_resident(&newly); !st) {
        return st;
      }
      if (auto st = charge_locked(this, newly); !st) {
        size_t dropped = 0;
        (void)as.unlock_all_mapped(&dropped);
        mm_->locked = 0;
        return st;
      }
    }
  }
  return kok();
}

KStatus Process::munlockall() {
  if (state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  mm_->policy = VmPolicy{};
  size_t unlocked = 0;
  if (auto st = as.unlock_all_mapped(&unlocked); !st) {
    return st;
  }
  mm_->locked = 0;
  return kok();
}

int64_t Process::set_umask(uint32_t mask) {
  if (current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  return current->fds.set_umask(mask);
}

Thread* Process::find_visible_thread(uint32_t tid) {
  Thread* t = nullptr;
  if (tid <= DAVEOS_PID_CAP) {
    Process* p = Ns::find_visible(tid);
    if (p && p->thread && (p->thread->uflags & THREAD_UF_MAIN)) t = p->thread;
  } else {
    for (size_t i = 0; i < scheduler.slot_count(); ++i) {
      Thread* candidate = scheduler.thread_slot(i);
      if (candidate && candidate->tid == tid && candidate->state != THREAD_UNUSED &&
          candidate->proc && Ns::visible_in_current_pidns(candidate->proc)) {
        t = candidate;
        break;
      }
    }
  }
  if (!t || !t->proc || t->proc->exiting_ || t->state == THREAD_DEAD ||
      t->state == THREAD_UNUSED || (t->uflags & (THREAD_UF_EXITED | THREAD_UF_EXIT_REQ)))
    return nullptr;
  return t;
}

static Thread* find_sched_thread(uint32_t tid) {
  if (!tid) return scheduler.current;
  return Process::find_visible_thread(tid);
}

static int clamp_nice(int value) {
  if (value < PROC_NICE_MIN) return PROC_NICE_MIN;
  if (value > PROC_NICE_MAX) return PROC_NICE_MAX;
  return value;
}

int64_t Process::setpriority(int which, uint32_t who, int niceval) {
  if (!current || current->state != PROC_LIVE || which != PROC_PRIO_PROCESS)
    return -DAVEOS_EINVAL;
  Thread* t = find_sched_thread(who);
  if (!t || !t->proc) return -DAVEOS_ESRCH;
  const bool privileged = Ns::capable(Ns::init_user(), kCapSysNice);
  if (t->proc->euid() != current->euid() && !privileged) return -DAVEOS_EPERM;
  niceval = clamp_nice(niceval);
  if (niceval < t->sched_nice && !privileged) return -DAVEOS_EACCES;
  t->sched_nice = static_cast<int8_t>(niceval);
  if ((t->sched_policy & ~SCHED_RESET_ON_FORK) == SCHED_OTHER)
    t->slice_left = sched_slice(t);
  return 0;
}

int64_t Process::getpriority(int which, uint32_t who) {
  if (!current || current->state != PROC_LIVE || which != PROC_PRIO_PROCESS)
    return -DAVEOS_EINVAL;
  Thread* t = find_sched_thread(who);
  if (!t || !t->proc) return -DAVEOS_ESRCH;
  return 20 - t->sched_nice;
}

/* Both scheduling ABIs commit the complete request only after validating
 * it. A user namespace must not grant RT priority on the host run queues. */
static int64_t apply_sched(Thread* t, uint32_t bits, uint32_t prio, int nice) {
  uint32_t pol = bits & ~SCHED_RESET_ON_FORK;
  if (pol != SCHED_OTHER && pol != SCHED_FIFO && pol != SCHED_RR) {
    return -DAVEOS_EINVAL;
  }
  if (pol == SCHED_OTHER ? prio != 0 : (prio < 1 || prio > 99)) {
    return -DAVEOS_EINVAL;
  }
  if (kSafetyBuild && pol != SCHED_OTHER && prio > 50) {
    /* Priorities 51-99 map onto the reserved safety band. */
    return -DAVEOS_EPERM;
  }
  if (!Ns::capable(Ns::init_user(), kCapSysNice) &&
      (t->proc->euid() != Process::current->euid() ||
       (pol != SCHED_OTHER && (prio > t->rt_prio ||
                              pol != (t->sched_policy & ~SCHED_RESET_ON_FORK))) ||
       (pol == SCHED_OTHER && nice < t->sched_nice) ||
       ((t->sched_policy & SCHED_RESET_ON_FORK) && !(bits & SCHED_RESET_ON_FORK)))) {
    return -DAVEOS_EPERM;
  }
  if (pol == SCHED_OTHER) t->sched_nice = static_cast<int8_t>(nice);
  t->sched_policy = bits;
  t->rt_prio = static_cast<uint8_t>(prio);
  uint8_t base = user_base_prio(t);
  bool boosted = t->priority < t->base_priority;
  uint8_t eff = base;
  if (boosted) {
    eff = t->priority < base ? t->priority : base;
  }
  t->base_priority = base;
  t->slice_left = sched_slice(t);
  scheduler.reprioritize(*t, eff);
  return 0;
}

int64_t Process::sched_setscheduler(uint32_t tid, int policy, int sched_priority) {
  if (!current || current->state != PROC_LIVE || !scheduler.current)
    return -DAVEOS_EINVAL;
  Thread* t = find_sched_thread(tid);
  if (!t || !t->proc) return -DAVEOS_ESRCH;
  return apply_sched(t, policy, sched_priority, t->sched_nice);
}

int64_t Process::sched_getscheduler(uint32_t tid) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  Thread* t = find_sched_thread(tid);
  if (t == nullptr || t->proc == nullptr) {
    return -DAVEOS_ESRCH;
  }
  if (t->proc != self && t->proc->euid() != self->euid() && self->euid() != 0) {
    return -DAVEOS_EPERM;
  }
  return static_cast<int64_t>(t->sched_policy);
}

static_assert(__builtin_offsetof(DaveOsSchedAttr, sched_util_min) ==
              DAVEOS_SCHED_ATTR_SIZE_VER0);
static_assert(sizeof(DaveOsSchedAttr) == 56);

int64_t Process::sched_setattr(int32_t tid, uintptr_t addr, uint32_t flags) {
  if (!current || current->state != PROC_LIVE || tid < 0 || !addr || flags)
    return -DAVEOS_EINVAL;
  DaveOsSchedAttr attr{};
  uint32_t size;
  if (!UAccess::copyin(&size, addr, sizeof(size))) return -DAVEOS_EFAULT;
  if (!size) size = DAVEOS_SCHED_ATTR_SIZE_VER0;
  auto bad_size = [&]() -> int64_t {
    uint32_t known = sizeof(attr);
    return UAccess::copyout(addr, &known, sizeof(known)) ? -DAVEOS_E2BIG
                                                        : -DAVEOS_EFAULT;
  };
  if (size < DAVEOS_SCHED_ATTR_SIZE_VER0 || size > PAGE_SIZE) return bad_size();
  if (addr > USER_VA_MAX - size) return -DAVEOS_EFAULT;
  if (!UAccess::copyin(&attr, addr, size < sizeof(attr) ? size : sizeof(attr)))
    return -DAVEOS_EFAULT;
  for (size_t off = sizeof(attr); off < size;) {
    uint8_t tail[64];
    size_t n = size - off < sizeof(tail) ? size - off : sizeof(tail);
    if (!UAccess::copyin(tail, addr + off, n)) return -DAVEOS_EFAULT;
    for (size_t i = 0; i < n; ++i) if (tail[i]) return bad_size();
    off += n;
  }
  constexpr uint64_t supported = DAVEOS_SCHED_FLAG_RESET_ON_FORK |
      DAVEOS_SCHED_FLAG_KEEP_POLICY | DAVEOS_SCHED_FLAG_KEEP_PARAMS;
  if (attr.sched_flags & ~supported) return -DAVEOS_EINVAL;
  // Resolve the target after the last potentially blocking user access.
  Thread* t = find_sched_thread(static_cast<uint32_t>(tid));
  if (!t || !t->proc) return -DAVEOS_ESRCH;
  uint32_t policy = attr.sched_flags & DAVEOS_SCHED_FLAG_KEEP_POLICY
                        ? t->sched_policy & ~SCHED_RESET_ON_FORK : attr.sched_policy;
  if (policy & SCHED_RESET_ON_FORK) return -DAVEOS_EINVAL;
  bool keep = attr.sched_flags & DAVEOS_SCHED_FLAG_KEEP_PARAMS;
  int nice = keep ? t->sched_nice : clamp_nice(attr.sched_nice);
  // Accept the configured fair slice returned by getattr, not an arbitrary
  // runtime that our nice-based scheduler cannot honor.
  if (!keep && policy == SCHED_OTHER && attr.sched_runtime &&
      attr.sched_runtime != sched_other_slice(nice) * Scheduler::kCpuTickNs &&
      attr.sched_runtime != sched_slice(t) * Scheduler::kCpuTickNs)
    return -DAVEOS_ENOTSUP;
  if (attr.sched_flags & DAVEOS_SCHED_FLAG_RESET_ON_FORK)
    policy |= SCHED_RESET_ON_FORK;
  return apply_sched(t, policy, keep ? t->rt_prio : attr.sched_priority, nice);
}

int64_t Process::sched_getattr(int32_t tid, uintptr_t attr_uaddr,
                               uint32_t size, uint32_t flags) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE || tid < 0 ||
      attr_uaddr == 0 || size < DAVEOS_SCHED_ATTR_SIZE_VER0 ||
      size > PAGE_SIZE || flags != 0) {
    return -DAVEOS_EINVAL;
  }
  Thread* t = find_sched_thread(static_cast<uint32_t>(tid));
  if (t == nullptr || t->proc == nullptr) {
    return -DAVEOS_ESRCH;
  }
  if (t->proc != self && t->proc->euid() != self->euid() && self->euid() != 0) {
    return -DAVEOS_EPERM;
  }

  /* Linux range-checks the request but writes only the known prefix. */
  if (attr_uaddr > USER_VA_MAX - size) {
    return -DAVEOS_EFAULT;
  }
  DaveOsSchedAttr attr{};
  attr.size = size < sizeof(attr) ? size : sizeof(attr);
  uint32_t const policy = t->sched_policy;
  attr.sched_policy = policy & ~SCHED_RESET_ON_FORK;
  if (policy & SCHED_RESET_ON_FORK) {
    attr.sched_flags = DAVEOS_SCHED_FLAG_RESET_ON_FORK;
  }
  if (attr.sched_policy == SCHED_OTHER) {
    attr.sched_nice = t->sched_nice;
    /* Linux 6.12+ reports the configured fair slice, not the time left. */
    attr.sched_runtime = sched_other_slice(attr.sched_nice) * Scheduler::kCpuTickNs;
  } else {
    attr.sched_priority = t->rt_prio;
  }
  if (!UAccess::copyout(attr_uaddr, &attr, attr.size)) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t Process::sched_getparam(uint32_t tid, uintptr_t param_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  if (param_uaddr == 0) {
    return -DAVEOS_EINVAL;
  }
  Thread* t = find_sched_thread(tid);
  if (t == nullptr || t->proc == nullptr) {
    return -DAVEOS_ESRCH;
  }
  if (t->proc != self && t->proc->euid() != self->euid() && self->euid() != 0) {
    return -DAVEOS_EPERM;
  }
  int prio = t->rt_prio;
  if (!UAccess::copyout(param_uaddr, &prio, sizeof(prio))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t Process::sched_setparam(uint32_t tid, uintptr_t param_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  if (param_uaddr == 0) {
    return -DAVEOS_EINVAL;
  }
  int prio = 0;
  if (!UAccess::copyin(&prio, param_uaddr, sizeof(prio))) {
    return -DAVEOS_EFAULT;
  }
  Thread* t = find_sched_thread(tid);
  if (t == nullptr || t->proc == nullptr) {
    return -DAVEOS_ESRCH;
  }
  return sched_setscheduler(tid, static_cast<int>(t->sched_policy), prio);
}

int64_t Process::sched_rr_get_interval(uint32_t tid, uintptr_t ts_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  if (ts_uaddr == 0) {
    return -DAVEOS_EFAULT;
  }
  Thread* t = find_sched_thread(tid);
  if (t == nullptr || t->proc == nullptr) {
    return -DAVEOS_ESRCH;
  }
  if (t->proc != self && t->proc->euid() != self->euid() && self->euid() != 0) {
    return -DAVEOS_EPERM;
  }
  uint8_t slice = sched_slice(t);
  if (slice == 0) {
    slice = 1;
  }
  struct {
    int64_t tv_sec;
    int64_t tv_nsec;
  } ts;
  uint64_t ns = static_cast<uint64_t>(slice) * 10000000ull;
  ts.tv_sec = static_cast<int64_t>(ns / 1000000000ull);
  ts.tv_nsec = static_cast<int64_t>(ns % 1000000000ull);
  if (!UAccess::copyout(ts_uaddr, &ts, sizeof(ts))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

KStatus Process::prlimit64(uint32_t pid, int resource, uintptr_t new_uaddr,
                           uintptr_t old_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (resource < 0 || resource >= DAVEOS_RLIMIT_NLIMITS) {
    return kerr(KError::Inval);
  }
  Process* target = self;
  if (pid != 0 && pid != self->id) {
    /* No cross-process rlimit changes yet (would need ptrace-like creds). */
    return kerr(KError::Inval);
  }

  /* The two user buffers can overlap. Snapshot the input before copyout. */
  DaveOsRlimit neu{};
  if (new_uaddr != 0 && !UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  DaveOsRlimit old = target->rlimits[resource];
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (new_uaddr == 0) {
    return kok();
  }

  if (neu.soft > neu.hard) {
    return kerr(KError::Inval);
  }
  uint64_t ceiling =
      rlimit_ceiling(resource, scheduler.threads_max(), FdTable::nr_open());
  if (neu.hard > ceiling) {
    return kerr(KError::Inval);
  }
  if (resource == DAVEOS_RLIMIT_NOFILE && neu.soft == 0) {
    return kerr(KError::Inval);
  }
  /* Soft may sit below currently open fds / live procs; new allocs fail. */
  target->rlimits[resource] = neu;
  if (resource == DAVEOS_RLIMIT_NOFILE) {
    target->fds.set_nofile(static_cast<size_t>(neu.soft));
  }
  return kok();
}

namespace {

static_assert(sizeof(DaveOsThreadCreate) == 32);

struct PreparedStack {
  uintptr_t map_base = 0; /* kernel mapping to drop on exit; 0 = caller-owned */
  size_t map_size = 0;
  uintptr_t sp = 0;
};

void release_mapped_stack(Process* p, const PreparedStack& stk) {
  if (stk.map_base != 0 && stk.map_size != 0) {
    (void)p->munmap(stk.map_base, stk.map_size);
  }
}

/* Every page overlapping [base, base + len) is a writable user mapping. */
bool user_range_writable(const AddrSpace& as, uintptr_t base, size_t len) {
  if (len == 0 || base < USER_VA_MIN || base + len < base ||
      base + len > USER_VA_MAX) {
    return false;
  }
  uintptr_t first = base & ~(PAGE_SIZE - 1u);
  uintptr_t last = page_align_up(base + len);
  for (uintptr_t a = first; a < last; a += PAGE_SIZE) {
    Pgtable::Leaf leaf;
    if (!Pgtable::lookup(as.root, a, &leaf) ||
        !vmm_prot_wants_write(leaf.prot)) {
      return false;
    }
  }
  return true;
}

/* Build the user stack described by |req|. A caller-owned stack is not mapped
 * here and is not freed when the thread exits. A kernel stack is one mapping:
 * an optional PROT_NONE guard, then the usable stack above it. */
KStatus prepare_thread_stack(Process* p, const DaveOsThreadCreate& req,
                             PreparedStack* out) {
  uint64_t want = req.stack_size;
  if (want == 0) {
    if (req.stack_base != 0) {
      return kerr(KError::Inval);
    }
    want = USER_THREAD_STACK_SIZE;
  }
  if (want < DAVEOS_THREAD_STACK_MIN || want > USER_STACK_MAX) {
    return kerr(KError::Inval);
  }
  const uint64_t lim = p->rlimits[DAVEOS_RLIMIT_STACK].soft;
  if (lim != DAVEOS_RLIM_INFINITY && want > lim) {
    return kerr(KError::Inval);
  }

  if (req.stack_base != 0) {
    if (req.stack_base > UINT64_MAX - want) {
      return kerr(KError::Inval);
    }
    uintptr_t base = static_cast<uintptr_t>(req.stack_base);
    size_t size = static_cast<size_t>(want);
    if (!user_range_writable(p->as, base, size)) {
      return kerr(KError::Inval);
    }
    uintptr_t top = (base + size) & ~uintptr_t{0xf};
    if (top <= base) {
      return kerr(KError::Inval);
    }
    out->map_base = 0;
    out->map_size = 0;
    out->sp = top;
    return kok();
  }

  if (req.guard_size > USER_STACK_MAX) {
    return kerr(KError::Inval);
  }
  size_t guard = req.guard_size == 0
                     ? (kSafetyBuild ? PAGE_SIZE : 0)
                     : static_cast<size_t>(page_align_up(req.guard_size));
  size_t stack = static_cast<size_t>(page_align_up(want));
  if ((lim != DAVEOS_RLIM_INFINITY && stack > lim) ||
      guard > SIZE_MAX - stack) {
    return kerr(KError::Inval);
  }
  size_t total = guard + stack;
  auto mapped = p->mmap(0, total, DAVEOS_PROT_READ | DAVEOS_PROT_WRITE,
                        DAVEOS_MAP_PRIVATE | DAVEOS_MAP_ANONYMOUS, -1, 0);
  if (!mapped) {
    return kerr(mapped.error());
  }
  uintptr_t base = static_cast<uintptr_t>(*mapped);
  if (guard != 0) {
    if (auto st = p->mprotect(base, guard, 0); !st) {
      (void)p->munmap(base, total);
      return st;
    }
  }
  out->map_base = base;
  out->map_size = total;
  out->sp = (base + total) & ~uintptr_t{0xf};
  return kok();
}

}  // namespace

KResult<int64_t> Process::thread_create(uintptr_t fn, uintptr_t arg,
                                        uintptr_t tls_init_fn,
                                        uintptr_t tls_fini_fn,
                                        uintptr_t attr_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || fn == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (nproc_blocked(p)) {
    return kerr_t<int64_t>(KError::Again);
  }

  DaveOsThreadCreate req{};
  if (attr_uaddr == 0) {
    req.stack_size = USER_THREAD_STACK_SIZE;
  } else if (auto st = UAccess::copyin(&req, attr_uaddr, sizeof(req)); !st) {
    return kerr_t<int64_t>(KError::Fault);
  } else if (req.reserved != 0 ||
             (req.flags & ~uint32_t{DAVEOS_THREAD_DETACHED}) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  /* TLS first so a following guarded stack is not coalesced with it in
   * /proc/pid/maps. The guard then separates the two writable regions. */
  uintptr_t tls_base = 0;
  size_t tls_size = 0;
  uint64_t tp = 0;
  if (auto st = UThread::alloc_tls(p, &tls_base, &tls_size, &tp); !st) {
    return kerr_t<int64_t>(KError::Nomem);
  }

  PreparedStack stk{};
  if (auto st = prepare_thread_stack(p, req, &stk); !st) {
    (void)p->munmap(tls_base, tls_size);
    return kerr_t<int64_t>(st.error());
  }

  void* kstack = thread_alloc_kstack();
  if (kstack == nullptr) {
    release_mapped_stack(p, stk);
    (void)p->munmap(tls_base, tls_size);
    return kerr_t<int64_t>(KError::Nomem);
  }

  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    thread_free_kstack(kstack);
    release_mapped_stack(p, stk);
    (void)p->munmap(tls_base, tls_size);
    return kerr_t<int64_t>(KError::Nomem);
  }

  TrapFrame* frame =
      user_init_frame(kstack, THREAD_KSTACK_SIZE, USER_THREAD_TRAMP_BASE, arg);
  frame->x[19] = fn;
  frame->x[20] = arg;
  frame->x[21] = tls_init_fn;
  frame->x[22] = tls_fini_fn;

  t->name = "uthread";
  if (scheduler.current != nullptr) {
    Landlock::inherit(*t, *scheduler.current);
#if DAVEOS_CONFIG_BPF
    Seccomp::inherit(*t, *scheduler.current);
#endif
  }
  assign_user_sched(t, scheduler.current);
  t->user_sp = stk.sp;
  t->kstack = kstack;
  t->kstack_size = THREAD_KSTACK_SIZE;
  t->sp = frame;
  t->ustack_base = stk.map_base;
  t->ustack_size = stk.map_size;
  t->stack_guard = req.stack_base == 0 ? page_align_up(req.guard_size) : 0;
  t->stack_low = req.stack_base != 0 ? req.stack_base : stk.map_base + t->stack_guard;
  t->stack_bytes = req.stack_base != 0 ? req.stack_size : stk.map_size - t->stack_guard;
  t->tls_base = tls_base;
  t->tls_size = tls_size;
  t->user_tls = tp;
  UThread::link(p, t, false);
  if (scheduler.current != nullptr) {
    t->sig_mask = scheduler.current->sig_mask;
  }
  if ((req.flags & DAVEOS_THREAD_DETACHED) != 0) {
    t->uflags = static_cast<uint8_t>((t->uflags & ~THREAD_UF_JOINABLE) |
                                     THREAD_UF_DETACHED);
  }
  scheduler.make_ready(*t);
  return static_cast<int64_t>(t->tid);
}

KStatus Process::thread_join(uint32_t tid, uintptr_t result_uaddr) {
  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || self == nullptr || self->proc != p || tid == 0 ||
      tid == self->tid) {
    return kerr(KError::Inval);
  }

  Thread* target = p->find_thread(tid);
  if (target == nullptr) {
    return kerr(KError::NotFound);
  }
  if ((target->uflags & THREAD_UF_MAIN) != 0 ||
      (target->uflags & THREAD_UF_DETACHED) != 0 ||
      (target->uflags & THREAD_UF_JOINABLE) == 0) {
    return kerr(KError::Inval);
  }
  if (target->joiner != nullptr && target->joiner != self) {
    return kerr(KError::Inval);
  }

  if ((target->uflags & THREAD_UF_EXITED) == 0) {
    IrqSave lock;
    if ((target->uflags & THREAD_UF_EXITED) == 0) {
      target->joiner = self;
      target->join_result_uaddr = result_uaddr;
      thread_arm_io_cancel(*self, &cancel_thread_join_io, target);
      self->state = THREAD_WAITING;
      return kerr(KError::IoBlock);
    }
  }

  /* Already exited: claim the reap under lock before the copyout, which
   * can sleep. Without the claim a sibling thread could join or detach
   * the same target during the copy and finish it twice. */
  int code = 0;
  {
    IrqSave lock;
    if ((target->uflags & THREAD_UF_DETACHED) != 0 ||
        (target->uflags & THREAD_UF_JOINABLE) == 0) {
      return kerr(KError::Inval);
    }
    if (target->joiner != nullptr && target->joiner != self) {
      return kerr(KError::Inval);
    }
    target->joiner = self;
    code = target->exit_code;
  }
  if (result_uaddr != 0 &&
      !UAccess::copyout(result_uaddr, &code, sizeof(code))) {
    IrqSave lock;
    if (target->joiner == self) {
      target->joiner = nullptr;
    }
    return kerr(KError::Fault);
  }
  {
    IrqSave lock;
    if (target->joiner != self) {
      return kerr(KError::Inval);
    }
    target->joiner = nullptr;
    target->uflags |= THREAD_UF_DETACHED;
    target->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
  }
  UThread::finish_exit(target);
  return kok();
}

int64_t Process::thread_kick(uint32_t tid) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || tid == 0) {
    return -DAVEOS_EINVAL;
  }
  Thread* t = p->find_thread(tid);
  if (t == nullptr || (t->uflags & THREAD_UF_EXITED) != 0) {
    return -DAVEOS_ESRCH;
  }
  if (t == scheduler.current) {
    return 0;
  }
  int64_t partial = -1;
  if (thread_cancel_io(*t, &partial)) {
    IrqSave lock;
    t->io_cancelled = 1;
    t->io_cancel_partial = partial;
    t->kick_eintr = 1;
  } else {
    IrqSave lock;
    t->kicked = 1;
  }
  if (t->state == THREAD_WAITING || t->state == THREAD_SLEEPING) {
    scheduler.wake(*t);
  }
  return 0;
}

KStatus Process::thread_detach(uint32_t tid) {
  Process* p = current;
  if (p == nullptr || tid == 0) {
    return kerr(KError::Inval);
  }
  Thread* target = p->find_thread(tid);
  if (target == nullptr) {
    return kerr(KError::NotFound);
  }
  if ((target->uflags & THREAD_UF_MAIN) != 0 ||
      (target->uflags & THREAD_UF_DETACHED) != 0 ||
      (target->uflags & THREAD_UF_JOINABLE) == 0) {
    return kerr(KError::Inval);
  }
  bool exited = false;
  {
    IrqSave lock;
    if (target->joiner != nullptr) {
      return kerr(KError::Inval); /* a join owns the reap */
    }
    if ((target->uflags & THREAD_UF_DETACHED) != 0 ||
        (target->uflags & THREAD_UF_JOINABLE) == 0) {
      return kerr(KError::Inval);
    }
    target->uflags |= THREAD_UF_DETACHED;
    target->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
    exited = (target->uflags & THREAD_UF_EXITED) != 0;
  }
  if (exited) {
    UThread::finish_exit(target);
  }
  return kok();
}

void Process::thread_exit(int status, bool thread_only) {
  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || self == nullptr || self->proc != p) {
    return;
  }
  self->exit_code = status;
  if ((!thread_only && (self->uflags & THREAD_UF_MAIN) != 0) || p->live_threads <= 1) {
    p->exit_with(status);
    return;
  }
  /* CLONE_CHILD_CLEARTID: zero the word and wake one futex waiter. */
  if (self->clear_tid_uaddr != 0) {
    uint32_t zero = 0;
    if (UAccess::copyout(self->clear_tid_uaddr, &zero, sizeof(zero))) {
      (void)futex_wake(self->clear_tid_uaddr, 1, false);
    }
    self->clear_tid_uaddr = 0;
  }
  UThread::finish_exit(self);
}

KResult<int64_t> Process::clone_thread(TrapFrame& frame, const CloneArgs& args) {
  TrapFrame* tf = &frame;
  const uint64_t flags = args.flags;
  /* A thread shares the address space, fd table, cwd and signal handlers. */
  constexpr uint64_t k_need = DAVEOS_CLONE_VM | DAVEOS_CLONE_FS |
                              DAVEOS_CLONE_FILES | DAVEOS_CLONE_SIGHAND |
                              DAVEOS_CLONE_THREAD;
  constexpr uint64_t k_thread_ok = k_need | DAVEOS_CLONE_SYSVSEM |
                                   DAVEOS_CLONE_SETTLS |
                                   DAVEOS_CLONE_PARENT_SETTID |
                                   DAVEOS_CLONE_CHILD_SETTID |
                                   DAVEOS_CLONE_CHILD_CLEARTID;
  /* Linux: a thread has no exit signal, and CLONE_PIDFD is not allowed. */
  if ((flags & k_need) != k_need || (flags & ~k_thread_ok) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (((flags & DAVEOS_CLONE_PARENT_SETTID) != 0 && args.parent_tid == 0) ||
      ((flags & DAVEOS_CLONE_CHILD_SETTID) != 0 && args.child_tid == 0) ||
      ((flags & DAVEOS_CLONE_CHILD_CLEARTID) != 0 && args.child_tid == 0)) {
    return kerr_t<int64_t>(KError::Inval);
  }

  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || tf == nullptr || p->state != PROC_LIVE ||
      p->live_threads == 0 || self == nullptr || self->proc != p) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (nproc_blocked(p)) {
    return kerr_t<int64_t>(KError::Again);
  }

  void* kstack = thread_alloc_kstack();
  if (kstack == nullptr) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  uintptr_t top =
      (reinterpret_cast<uintptr_t>(kstack) + THREAD_KSTACK_SIZE) &
      ~(uintptr_t)0xf;
  TrapFrame* cf = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memcpy(cf, tf, sizeof(*cf));
  cf->x[0] = 0; /* clone return value in the new thread */

  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    thread_free_kstack(kstack);
    return kerr_t<int64_t>(KError::Nomem);
  }
  t->name = "user";
  assign_user_sched(t, self);
  t->user_sp = args.child_stack != 0 ? args.child_stack : cpu_get_user_sp();
  t->stack_low = 0;
  t->stack_bytes = 0;
  t->stack_guard = 0;
  t->kstack = kstack;
  t->kstack_size = THREAD_KSTACK_SIZE;
  t->sp = cf;
  t->user_tls = (flags & DAVEOS_CLONE_SETTLS) != 0 ? args.tls : self->user_tls;
  /* sigaltstack is not inherited by a clone. */
  t->sig_ss_flags = DAVEOS_SS_DISABLE;
  t->clear_tid_uaddr =
      (flags & DAVEOS_CLONE_CHILD_CLEARTID) != 0 ? args.child_tid : 0;
  UThread::link(p, t, false);
  t->sig_mask = self->sig_mask;
  /* No join for clone threads: the tid word is the completion signal. */
  t->uflags = static_cast<uint8_t>((t->uflags & ~THREAD_UF_JOINABLE) |
                                   THREAD_UF_DETACHED | THREAD_UF_CLONE);

  int32_t tid32 = static_cast<int32_t>(t->tid);
  bool tid_ok = true;
  if ((flags & DAVEOS_CLONE_PARENT_SETTID) != 0) {
    tid_ok = UAccess::copyout(args.parent_tid, &tid32, sizeof(tid32)).has_value();
  }
  if (tid_ok && (flags & DAVEOS_CLONE_CHILD_SETTID) != 0) {
    tid_ok = UAccess::copyout(args.child_tid, &tid32, sizeof(tid32)).has_value();
  }
  if (!tid_ok) {
#if DAVEOS_CONFIG_BPF
    Seccomp::detach(*t);
#endif
    UThread::unlink(p, t);
    p->live_threads--;
    scheduler.free_thread(*t);
    thread_free_kstack(kstack);
    return kerr_t<int64_t>(KError::Fault);
  }
  Landlock::inherit(*t, *self);
#if DAVEOS_CONFIG_BPF
  Seccomp::inherit(*t, *self);
#endif
  scheduler.make_ready(*t);
  return static_cast<int64_t>(t->tid);
}

/* Bit 63 marks a physical-address wait key. User VAs and RAM PAs sit below it. */
static constexpr uintptr_t kAddrWaitPhys = uintptr_t{1} << 63;

/*
 * Private memory is keyed by the virtual address. A MAP_SHARED leaf is keyed
 * by the physical address of the word, which is the same in every process
 * that maps the page. |cross| false (FUTEX_PRIVATE) always uses the virtual
 * key, so a shared page still wakes only tasks sharing the caller's mm.
 */
static uintptr_t addr_wait_key(Process* p, uintptr_t uaddr, bool cross) {
  if (!cross || p == nullptr || p->as.root == nullptr) {
    return uaddr;
  }
  Pgtable::Leaf leaf{};
  const uintptr_t page = uaddr & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
  if (!Pgtable::lookup(p->as.root, page, &leaf) || !leaf.shared ||
      leaf.pa == 0) {
    return uaddr;
  }
  return kAddrWaitPhys | (leaf.pa + (uaddr - page));
}

static void wake_proc_locked(Process* proc, uintptr_t key, int64_t max_wake,
                             uint32_t mask, int64_t* woken) {
  for (Thread* t = proc->threads; t != nullptr && *woken < max_wake;
       t = t->proc_next) {
    if (t->addr_wait_addr != key || t == scheduler.current ||
        (t->addr_wait_mask & mask) == 0) {
      continue;
    }
    t->addr_wait_addr = 0;
    thread_complete_io(*t, 0);
    if (t->state == THREAD_WAITING || t->state == THREAD_SLEEPING) {
      scheduler.wake(*t);
      (*woken)++;
    }
  }
}

static int64_t wake_addr_key(Process* self, uintptr_t key, int64_t max_wake,
                             uint32_t mask) {
  int64_t woken = 0;
  IrqSave lock;
  if ((key & kAddrWaitPhys) == 0) {
    if (self == nullptr) return 0;
    wake_proc_locked(self, key, max_wake, mask, &woken);
    if (self->as.shared()) {
      for (Process* p = self->mm_->owner; p && woken < max_wake; p = p->mm_next_) {
        if (p != self && p->as.root == self->as.root)
          wake_proc_locked(p, key, max_wake, mask, &woken);
      }
    }
    return woken;
  }
  if (proc_table == nullptr) {
    return 0;
  }
  for (size_t i = 0; i < proc_table->size() && woken < max_wake; i++) {
    Process* proc = (*proc_table)[i].get();
    if (proc == nullptr) {
      continue;
    }
    wake_proc_locked(proc, key, max_wake, mask, &woken);
  }
  return woken;
}

/*
 * Park the current thread on |addr| until a wake or (timed) the sleep tick.
 * x0 is prefilled with the wait result: 0 for a wake (ADDR_WAKE overwrites
 * it), |timeout_x0| when a timed wait expires. |cross| selects the key
 * (see addr_wait_key).
 */
static KResult<int64_t> park_on_addr(Thread* self, uintptr_t addr,
                                     int64_t timeout_us, uint64_t timeout_x0,
                                     bool cross, uint32_t mask) {
  const uintptr_t key = addr_wait_key(Process::current, addr, cross);
  IrqSave lock;
  thread_arm_io_cancel(*self, &cancel_addr_wait_io, nullptr, 0, false);
  self->addr_wait_addr = key;
  self->addr_wait_mask = mask;
  if (timeout_us < 0) {
    self->state = THREAD_WAITING;
  } else {
    self->io_timed = 1;
    self->io_timeout_result = static_cast<int64_t>(timeout_x0);
    uint32_t ticks = 1;
    if (timeout_us > 10000) {
      ticks = static_cast<uint32_t>((timeout_us + 9999) / 10000);
    }
    scheduler.sleep_current(ticks);
  }
  return kerr_t<int64_t>(KError::IoBlock);
}

KResult<int64_t> Process::addr_wait(uintptr_t addr, uintptr_t expected_uaddr,
                                    size_t size, int64_t timeout_us) {
  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || self == nullptr || expected_uaddr == 0 ||
      timeout_us < -1 ||
      (size != 1 && size != 2 && size != 4 && size != 8)) {
    return kerr_t<int64_t>(KError::Inval);
  }

  uint8_t expected[8]{};
  if (!UAccess::copyin(expected, expected_uaddr, size)) {
    return kerr_t<int64_t>(KError::Fault);
  }

  uint8_t cur[8]{};
  if (!UAccess::copyin(cur, addr, size)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (memcmp(cur, expected, size) != 0) {
    return int64_t{0};
  }
  if (timeout_us == 0) {
    return int64_t{1};
  }

  return park_on_addr(self, addr, timeout_us, 1, true, ~uint32_t{0});
}

KResult<int64_t> Process::futex_wait(uintptr_t uaddr, uint32_t val,
                                     int64_t timeout_us, bool cross, uint32_t mask) {
  Process* p = current;
  Thread* self = scheduler.current;
  if (p == nullptr || self == nullptr || timeout_us < -1) {
    return kerr_t<int64_t>(KError::Inval);
  }

  uint8_t cur[4]{};
  if (!UAccess::copyin(cur, uaddr, sizeof(cur))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  uint32_t word = 0;
  memcpy(&word, cur, sizeof(word));
  if (word != val) {
    return kerr_t<int64_t>(KError::Again);
  }
  if (timeout_us == 0) {
    return int64_t{1};
  }
  return park_on_addr(self, uaddr, timeout_us,
                      static_cast<uint64_t>(-static_cast<int64_t>(DAVEOS_ETIMEDOUT)),
                      cross, mask);
}

KResult<int64_t> Process::futex_wake(uintptr_t addr, int64_t max_wake,
                                     bool cross, uint32_t mask) {
  Process* p = current;
  if (p == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const uintptr_t key = addr_wait_key(p, addr, cross);
  return wake_addr_key(p, key, max_wake, mask);
}

KResult<int64_t> Process::addr_wake(uintptr_t addr, int wake_all) {
  return futex_wake(addr, wake_all ? INT64_MAX : 1, true);
}

KResult<int64_t> Process::dlopen(uintptr_t path_uaddr, int flags) {
  constexpr int kRtldNoload = 4; /* Linux RTLD_NOLOAD */
  Process* p = current;
  if (p == nullptr || path_uaddr == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char path[256];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if ((flags & kRtldNoload) != 0) {
    DynObject* existing = DynLoad::find_by_name(p, path);
    if (existing == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    existing->refcount++;
    return static_cast<int64_t>(DynLoad::object_cookie(existing));
  }
  auto obj = DynLoad::load_path(p, path, 0);
  if (!obj) {
    return kerr_t<int64_t>(obj.error());
  }
  bool linked =
      DynLoad::find_by_cookie(p, DynLoad::object_cookie(*obj)) == *obj;
  if (linked) {
    /* Cache hit (incl. zygote fork inherit): refcount already bumped. */
    return static_cast<int64_t>(DynLoad::object_cookie(*obj));
  }
  DynLoad::link(p, *obj);
  if (auto st = DynLoad::load_needed_and_relocate(p, *obj); !st) {
    DynLoad::unlink(p, *obj);
    DynLoad::destroy(*obj);
    return kerr_t<int64_t>(st.error());
  }
  (void)DynLoad::run_init(p, *obj);
  return static_cast<int64_t>(DynLoad::object_cookie(*obj));
}

KResult<int64_t> Process::dlregister(uintptr_t path_uaddr, uintptr_t bias,
                                     uintptr_t map_start, uintptr_t map_end) {
  Process* p = current;
  if (p == nullptr || path_uaddr == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char path[256];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  auto obj = DynLoad::register_mapped_dso(p, path, bias, map_start, map_end);
  if (!obj) {
    return kerr_t<int64_t>(obj.error());
  }
  return static_cast<int64_t>(DynLoad::object_cookie(*obj));
}

KResult<int64_t> Process::dliterate(int64_t index, uintptr_t out_uaddr) {
  Process* p = current;
  if (p == nullptr || out_uaddr == 0 || index < 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  DynObject* obj = p->dyn_objects;
  for (int64_t i = 0; obj != nullptr && i < index; i++) {
    obj = obj->next;
  }
  if (obj == nullptr) {
    return static_cast<int64_t>(0);
  }
  DaveOsDlPhdr info{};
  info.load_bias = obj->load_bias;
  info.map_start = obj->map_start;
  info.map_end = obj->map_end;
  for (size_t i = 0; i < sizeof(info.name) - 1 && obj->name[i] != '\0'; i++) {
    info.name[i] = obj->name[i];
  }
  if (!UAccess::copyout(out_uaddr, &info, sizeof(info))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(1);
}

KResult<int64_t> Process::dlsym(uintptr_t handle, uintptr_t name_uaddr) {
  Process* p = current;
  if (p == nullptr || name_uaddr == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char name[128];
  if (!UAccess::copyinstr(name, name_uaddr, sizeof(name))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  DynObject* only = nullptr;
  if (handle != 0) {
    only = DynLoad::find_by_cookie(p, handle);
    if (only == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
  }
  uintptr_t addr = DynLoad::find_symbol(p, name, only);
  if (addr == 0) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  return static_cast<int64_t>(addr);
}

namespace {

KResult<int64_t> unload_mapped(Process* p, DynObject* o) {
  if (o->owns_mapping && o->map_end > o->map_start) {
    (void)p->munmap(o->map_start, o->map_end - o->map_start);
  }
  DynLoad::unlink(p, o);
  DynLoad::destroy(o);
  return static_cast<int64_t>(0);
}

KResult<int64_t> report_fini(DynObject* o, uintptr_t info_uaddr) {
  DynLoad::DynFini fin{};
  DynLoad::object_fini(o, &fin);
  DaveOsDlcloseInfo info{};
  info.fini = fin.fini;
  info.fini_array = fin.array;
  info.fini_count = fin.count;
  if (auto st = UAccess::copyout(info_uaddr, &info, sizeof(info)); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(1);
}

}  // namespace

KResult<int64_t> Process::dlclose(uintptr_t handle, uintptr_t info_uaddr) {
  Process* p = current;
  if (p == nullptr || handle == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  DynObject* o = DynLoad::find_by_cookie(p, handle);
  if (o == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  /* Phase 2: userspace has run fini, or this close asked not to. */
  if (info_uaddr == 0) {
    if (o->unloading) {
      return unload_mapped(p, o);
    }
    if (o->refcount > 1) {
      o->refcount--;
      return static_cast<int64_t>(0);
    }
    if (!o->owns_mapping) {
      return static_cast<int64_t>(0);
    }
    return unload_mapped(p, o);
  }
  if (o->unloading) {
    return report_fini(o, info_uaddr);
  }
  if (o->refcount > 1) {
    o->refcount--;
    return static_cast<int64_t>(0);
  }
  /* The exec image is pinned. Closing its last name hold must not unmap it. */
  if (!o->owns_mapping) {
    return static_cast<int64_t>(0);
  }
  DynLoad::DynFini fin{};
  DynLoad::object_fini(o, &fin);
  o->unloading = true;
  DynLoad::forget_name(p, o);
  if (fin.fini == 0 && fin.count == 0) {
    return unload_mapped(p, o);
  }
  DaveOsDlcloseInfo info{};
  info.fini = fin.fini;
  info.fini_array = fin.array;
  info.fini_count = fin.count;
  if (auto st = UAccess::copyout(info_uaddr, &info, sizeof(info)); !st) {
    /* The copyout can sleep; a sibling thread may have unloaded |o|
     * meanwhile. Re-validate by cookie (pointer comparison only) before
     * touching |o| again. */
    if (DynLoad::find_by_cookie(p, handle) == o) {
      o->unloading = false;
      DynLoad::remember_name(p, o);
    }
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(1);
}

namespace {

/* Whether a group |pgid| has a live member in session |sid|. */
bool GroupInSession(uint32_t pgid, uint32_t sid) {
  for (size_t pid = 1; pid <= Process::pid_slots(); pid++) {
    Process* p = Process::find(static_cast<uint32_t>(pid));
    if (p && p->state == PROC_LIVE && Ns::visible_in_current_pidns(p) &&
        p->pgid_ == pgid && p->sid_ == sid) {
      return true;
    }
  }
  return false;
}

void CapsToWords(const Process* p, CapData out[2]) {
  out[0].effective = static_cast<uint32_t>(p->cap_eff_);
  out[0].permitted = static_cast<uint32_t>(p->cap_perm_);
  out[0].inheritable = static_cast<uint32_t>(p->cap_inh_);
  out[1].effective = static_cast<uint32_t>(p->cap_eff_ >> 32);
  out[1].permitted = static_cast<uint32_t>(p->cap_perm_ >> 32);
  out[1].inheritable = static_cast<uint32_t>(p->cap_inh_ >> 32);
}

int CapWords(uint32_t version) { return version == kCapVersion1 ? 1 : 2; }

bool CapVersionKnown(uint32_t version) {
  return version == kCapVersion1 || version == kCapVersion2 ||
         version == kCapVersion3;
}

}  // namespace

int64_t Process::setpgid(uint32_t pid, uint32_t pgid) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  if (pid == 0) {
    pid = Ns::visible_pid(self);
  }
  if (pgid == 0) {
    pgid = pid;
  }
  Process* target = LiveProcess(pid);
  if (target == nullptr) {
    return -DAVEOS_ESRCH;
  }
  /* Only the caller or one of its children may be moved. */
  if (target != self && target->parent != self) {
    return -DAVEOS_ESRCH;
  }
  if (target->sid_ != self->sid_ || target->sid_ == target->id) {
    return -DAVEOS_EPERM; /* other session, or a session leader */
  }
  /* A group other than the target's own must already be in the session. */
  if (self->ns_.pid->level() != 0) {
    Process* group = Ns::find_visible(pgid);
    if (!group) return -DAVEOS_EPERM;
    pgid = group->id;
    pid = target->id;
  }
  if (pgid != pid && !GroupInSession(pgid, target->sid_)) {
    return -DAVEOS_EPERM;
  }
  target->pgid_ = pgid;
  return 0;
}

int64_t Process::getsid(uint32_t pid) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  Process* target = pid == 0 ? self : LiveProcess(pid);
  if (target == nullptr) {
    return -DAVEOS_ESRCH;
  }
  return static_cast<int64_t>(Ns::visible_group(target->sid_));
}

int64_t Process::getpgid(uint32_t pid) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  Process* target = pid == 0 ? self : LiveProcess(pid);
  if (target == nullptr) {
    return -DAVEOS_ESRCH;
  }
  return static_cast<int64_t>(Ns::visible_group(target->pgid_));
}

bool Process::pgrp_takes_signal(uint32_t pgid, int sig) {
  if (pgid == 0 || !daveos_sig_valid(sig)) {
    return false;
  }
  for (size_t pid = 1; pid <= pid_slots(); pid++) {
    Process* p = Process::find(static_cast<uint32_t>(pid));
    if (p == nullptr || p->pgid_ != pgid) {
      continue;
    }
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      continue;
    }
    if (p->sig_handler[sig] != DAVEOS_SIG_IGN) {
      return true;
    }
  }
  return false;
}

KStatus Process::kill_pgrp(uint32_t pgid, int sig, bool from_user) {
  if (pgid == 0) {
    return kerr(KError::Inval);
  }
  bool any = false;
  bool denied = false;
  KStatus last = kerr(KError::NotFound);
  for (size_t pid = 1; pid <= pid_slots(); pid++) {
    Process* p = Process::find(static_cast<uint32_t>(pid));
    if (p == nullptr || p->pgid_ != pgid || !Ns::visible_in_current_pidns(p)) {
      continue;
    }
    /* LIVE or STOPPED (SIGCONT must reach stopped members). */
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      continue;
    }
    any = true;
    last = kill(p->id, sig, from_user);
    if (last.error() == KError::Perm) {
      denied = true;
    }
  }
  if (denied) {
    return kerr(KError::Perm);
  }
  return any ? last : kerr(KError::NotFound);
}

uint32_t Process::tty_fg_pgid() {
  return current != nullptr ? fg_of_ctty(current->ctty_rdev_) : 0;
}

KStatus Process::tty_set_fg_pgid(uint32_t pgid) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  uint32_t* slot = fg_slot_of(self->ctty_rdev_);
  if (slot == nullptr) {
    return kerr(KError::Inval); /* ENOTTY */
  }
  if (pgid == 0) {
    return kerr(KError::Inval);
  }
  bool in_session = false;
  for (size_t pid = 1; pid <= pid_slots(); pid++) {
    Process* p = Process::find(static_cast<uint32_t>(pid));
    if (p != nullptr && p->pgid_ == pgid && p->sid_ == self->sid_ &&
        (p->state == PROC_LIVE || p->state == PROC_STOPPED)) {
      in_session = true;
      break;
    }
  }
  if (!in_session) {
    return kerr(KError::Inval);
  }
  *slot = pgid;
  return kok();
}

KStatus Process::tty_check_read() {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return kok();
  }
  const uint32_t fg = fg_of_ctty(self->ctty_rdev_);
  if (self->ctty_rdev_ == 0 || fg == 0 || self->pgid_ == fg) {
    return kok();
  }
  /* Orphaned process group / session leader: allow. */
  if (self->sid_ == self->id) {
    return kok();
  }
  /* POSIX: if SIGTTIN is ignored or blocked, the read proceeds. */
  uint64_t handler = self->sig_handler[DAVEOS_SIGTTIN];
  if (handler == DAVEOS_SIG_IGN ||
      signal_blocked(scheduler.current, DAVEOS_SIGTTIN)) {
    return kok();
  }
  (void)kill_pgrp(self->pgid_, DAVEOS_SIGTTIN);
  /* Error return so syscall_dispatch runs deliver_signals (default: stop). */
  return io_nonblock_now() ? kerr(KError::Again) : kerr(KError::Intr);
}

KStatus Process::tty_check_write() {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return kok();
  }
  const uint32_t fg = fg_of_ctty(self->ctty_rdev_);
  if (self->ctty_rdev_ == 0 || fg == 0 || self->pgid_ == fg) {
    return kok();
  }
  if (self->sid_ == self->id) {
    return kok();
  }
  /* POSIX: SIGTTOU on a background write only when TOSTOP is set. */
  if (!tostop_of_ctty(self->ctty_rdev_)) {
    return kok();
  }
  /* POSIX: if SIGTTOU is ignored or blocked, the write proceeds. */
  uint64_t handler = self->sig_handler[DAVEOS_SIGTTOU];
  if (handler == DAVEOS_SIG_IGN ||
      signal_blocked(scheduler.current, DAVEOS_SIGTTOU)) {
    return kok();
  }
  (void)kill_pgrp(self->pgid_, DAVEOS_SIGTTOU);
  return io_nonblock_now() ? kerr(KError::Again) : kerr(KError::Intr);
}

bool Process::tty_input_control(char c) {
  if (g_console_fg_pgid == 0) {
    return false;
  }
  const ConsoleSignals sigs = console_signals();
  if (!sigs.isig) {
    return false;
  }
  const unsigned char uc = static_cast<unsigned char>(c);
  int sig = 0;
  if (sigs.vintr != 0 && uc == sigs.vintr) {
    sig = DAVEOS_SIGINT;
  } else if (sigs.vquit != 0 && uc == sigs.vquit) {
    sig = DAVEOS_SIGQUIT;
  } else if (sigs.vsusp != 0 && uc == sigs.vsusp) {
    sig = DAVEOS_SIGTSTP;
  } else {
    return false;
  }
  if (sig == DAVEOS_SIGINT) {
    /* ^C → SIGINT, unless the whole fg group ignores it. */
    bool any = false;
    bool all_ignore = true;
    for (size_t pid = 1; pid <= pid_slots(); pid++) {
      Process* p = Process::find(static_cast<uint32_t>(pid));
      if (p == nullptr || p->pgid_ != g_console_fg_pgid ||
          (p->state != PROC_LIVE && p->state != PROC_STOPPED)) {
        continue;
      }
      any = true;
      if (p->sig_handler[DAVEOS_SIGINT] != DAVEOS_SIG_IGN) {
        all_ignore = false;
        break;
      }
    }
    if (any && all_ignore) {
      /* Job-control shells ignore SIGINT and cancel the line on the byte. */
      return false;
    }
  }
  (void)kill_pgrp(g_console_fg_pgid, sig);
  return true;
}

int64_t Process::cap_get(uintptr_t header_uaddr, uintptr_t data_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  CapHeader hdr{};
  if (!UAccess::copyin(&hdr, header_uaddr, sizeof(hdr))) {
    return -DAVEOS_EFAULT;
  }
  if (!CapVersionKnown(hdr.version)) {
    /* Report the preferred version; a query (null data) succeeds. */
    hdr.version = kCapVersion3;
    if (!UAccess::copyout(header_uaddr, &hdr, sizeof(hdr))) {
      return -DAVEOS_EFAULT;
    }
    return data_uaddr == 0 ? 0 : -DAVEOS_EINVAL;
  }
  if (data_uaddr == 0) {
    return -DAVEOS_EFAULT;
  }
  if (hdr.pid < 0) {
    return -DAVEOS_EINVAL;
  }
  Process* target = self;
  if (hdr.pid != 0 && static_cast<uint32_t>(hdr.pid) != Ns::visible_pid(self)) {
    target = LiveProcess(static_cast<uint32_t>(hdr.pid));
    if (target == nullptr) {
      return -DAVEOS_ESRCH;
    }
  }
  CapData words[2]{};
  CapsToWords(target, words);
  if (!UAccess::copyout(data_uaddr, words,
                        static_cast<size_t>(CapWords(hdr.version)) *
                            sizeof(CapData))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t Process::cap_set(uintptr_t header_uaddr, uintptr_t data_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  CapHeader hdr{};
  if (!UAccess::copyin(&hdr, header_uaddr, sizeof(hdr))) {
    return -DAVEOS_EFAULT;
  }
  if (!CapVersionKnown(hdr.version)) {
    hdr.version = kCapVersion3;
    if (!UAccess::copyout(header_uaddr, &hdr, sizeof(hdr))) {
      return -DAVEOS_EFAULT;
    }
    return -DAVEOS_EINVAL;
  }
  if (hdr.pid < 0 ||
      (hdr.pid != 0 && static_cast<uint32_t>(hdr.pid) != Ns::visible_pid(self))) {
    return -DAVEOS_EPERM; /* only the caller's own sets may be set */
  }
  if (data_uaddr == 0) {
    return -DAVEOS_EFAULT;
  }
  CapData words[2]{};
  if (!UAccess::copyin(words, data_uaddr,
                       static_cast<size_t>(CapWords(hdr.version)) *
                           sizeof(CapData))) {
    return -DAVEOS_EFAULT;
  }
  uint64_t eff = words[0].effective | (static_cast<uint64_t>(words[1].effective) << 32);
  uint64_t perm = words[0].permitted | (static_cast<uint64_t>(words[1].permitted) << 32);
  uint64_t inh = words[0].inheritable | (static_cast<uint64_t>(words[1].inheritable) << 32);

  /* Linux cap_capset(): checks against the current sets. */
  if ((perm & ~self->cap_perm_) != 0) {
    return -DAVEOS_EPERM; /* permitted may only shrink */
  }
  if ((eff & ~perm) != 0) {
    return -DAVEOS_EPERM; /* effective must be permitted */
  }
  uint64_t inh_allowed = CapHasBit(self->cap_eff_, kCapSetpcap)
                             ? kCapAllBits
                             : (self->cap_inh_ | self->cap_perm_);
  if ((inh & ~inh_allowed) != 0) {
    return -DAVEOS_EPERM; /* raising inheritable needs CAP_SETPCAP */
  }
  self->cap_eff_ = eff;
  self->cap_perm_ = perm;
  self->cap_inh_ = inh;
  self->cap_amb_ &= perm & inh;
  return 0;
}

int64_t Process::prctl(int option, uint64_t arg2, uint64_t arg3, uint64_t arg4,
                       uint64_t arg5) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  switch (option) {
#if DAVEOS_CONFIG_BPF
    case kPrGetSeccomp:
      return scheduler.current->seccomp ? 2 : 0;
    case kPrSetSeccomp:
      return Seccomp::set_mode(arg2, arg3);
#endif
    case kPrSetNoNewPrivs:
    case kPrGetNoNewPrivs:
      if (!scheduler.current || arg3 || arg4 || arg5 ||
          arg2 != (option == kPrSetNoNewPrivs ? 1u : 0u)) {
        return -DAVEOS_EINVAL;
      }
      if (option == kPrGetNoNewPrivs) return scheduler.current->no_new_privs;
      scheduler.current->no_new_privs = true;
      return 0;

    case kPrSetName: {
      char buf[16]{};
      if (!UAccess::copyinstr(buf, static_cast<uintptr_t>(arg2), sizeof(buf))) {
        return -DAVEOS_EFAULT;
      }
      memcpy(self->name, buf, sizeof(self->name));
      self->name[sizeof(self->name) - 1] = '\0';
      return 0;
    }

    case kPrGetName: {
      char buf[16]{};
      memcpy(buf, self->name, sizeof(buf));
      buf[sizeof(buf) - 1] = '\0';
      if (!UAccess::copyout(static_cast<uintptr_t>(arg2), buf, sizeof(buf))) {
        return -DAVEOS_EFAULT;
      }
      return 0;
    }

    case kPrGetDumpable:
      return self->dumpable_ ? 1 : 0;

    case kPrSetDumpable: {
      if (arg2 > 2) {
        return -DAVEOS_EINVAL;
      }
      /* 0 = not dumpable, 1 = dumpable, 2 = dumpable with privileged filter
         (treated as dumpable for now). */
      self->dumpable_ = (arg2 != 0);
      return 0;
    }

    case kPrSetTimerslack:
      self->timer_slack_ns_ = arg2 == 0 ? kDefaultTimerSlackNs : arg2;
      return 0;

    case kPrGetTimerslack:
      return static_cast<int64_t>(self->timer_slack_ns_);

    case kPrSetChildSubreaper:
      self->child_subreaper_ = (arg2 != 0);
      return 0;

    case kPrGetChildSubreaper: {
      /* arg2 is an int* in the caller's address space. */
      int v = self->child_subreaper_ ? 1 : 0;
      if (!UAccess::copyout(static_cast<uintptr_t>(arg2), &v, sizeof(v))) {
        return -DAVEOS_EFAULT;
      }
      return 0;
    }

    case kPrGetSecurebits:
      return static_cast<int64_t>(self->secbits_);

    case kPrSetSecurebits: {
      if (!CapHasBit(self->cap_eff_, kCapSetpcap)) {
        return -DAVEOS_EPERM;
      }
      uint64_t old = self->secbits_;
      if ((arg2 & ~(kSecbitsAll | kSecbitsLocks)) != 0) {
        return -DAVEOS_EPERM;
      }
      /* A locked securebit cannot change, and a lock cannot be cleared. */
      if ((((old & kSecbitsLocks) >> 1) & (old ^ arg2)) != 0 ||
          (old & kSecbitsLocks & ~arg2) != 0) {
        return -DAVEOS_EPERM;
      }
      self->secbits_ = static_cast<uint32_t>(arg2);
      return 0;
    }

    case kPrCapBsetRead:
      if (arg2 > static_cast<uint64_t>(kCapLastCap)) {
        return -DAVEOS_EINVAL;
      }
      return CapHasBit(self->cap_perm_, static_cast<int>(arg2)) ? 1 : 0;

    case kPrSetVma:
      /* Chromium PartitionAlloc names anonymous mappings. Ignore the name. */
      (void)arg2;
      (void)arg3;
      (void)arg4;
      (void)arg5;
      return 0;

    case kPrCapAmbient: {
      switch (arg2) {
        case kPrCapAmbientIsSet:
          if ((arg4 | arg5) != 0 || arg3 > kCapLastCap) {
            return -DAVEOS_EINVAL;
          }
          return CapHasBit(self->cap_amb_, static_cast<int>(arg3)) ? 1 : 0;
        case kPrCapAmbientRaise: {
          if ((arg4 | arg5) != 0 || arg3 > kCapLastCap) {
            return -DAVEOS_EINVAL;
          }
          int cap = static_cast<int>(arg3);
          if (!CapHasBit(self->cap_perm_, cap) ||
              !CapHasBit(self->cap_inh_, cap)) {
            return -DAVEOS_EPERM;
          }
          if ((self->secbits_ & kSecbitNoCapAmbientRaise) != 0) {
            return -DAVEOS_EPERM;
          }
          self->cap_amb_ |= 1ULL << cap;
          return 0;
        }
        case kPrCapAmbientLower:
          if ((arg4 | arg5) != 0 || arg3 > kCapLastCap) {
            return -DAVEOS_EINVAL;
          }
          self->cap_amb_ &= ~(1ULL << static_cast<int>(arg3));
          return 0;
        case kPrCapAmbientClearAll:
          if ((arg3 | arg4 | arg5) != 0) {
            return -DAVEOS_EINVAL;
          }
          self->cap_amb_ = 0;
          return 0;
        default:
          return -DAVEOS_EINVAL;
      }
    }

    default:
      return -DAVEOS_EINVAL;
  }
}

int64_t Process::set_affinity(uint32_t pid, size_t len, uintptr_t mask_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  if (len < kCpuMaskBytes) {
    return -DAVEOS_EINVAL;
  }
  uint8_t mask[kCpuSetBytes]{};
  size_t n = len < kCpuSetBytes ? len : kCpuSetBytes;
  if (!UAccess::copyin(mask, mask_uaddr, n)) {
    return -DAVEOS_EFAULT;
  }
  uint64_t want = 0;
  memcpy(&want, mask, sizeof(want));
  uint64_t online = cpu_online_mask();
  if ((want & online) == 0) {
    return -DAVEOS_EINVAL; /* no online CPU in the mask */
  }
  want &= online;
  Thread* thread = find_sched_thread(pid);
  if (!thread || !thread->proc) return -DAVEOS_ESRCH;
  if (thread->proc->euid_ != self->euid_ &&
      !Ns::capable(thread->proc->ns_.user.get(), kCapSysNice))
    return -DAVEOS_EPERM;
  scheduler.set_affinity(*thread, want);
  return 0;
}

int64_t Process::get_affinity(uint32_t pid, size_t len, uintptr_t mask_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return -DAVEOS_EINVAL;
  }
  Thread* thread = find_sched_thread(pid);
  if (!thread || !thread->proc) return -DAVEOS_ESRCH;
  if (len < kCpuMaskBytes) {
    return -DAVEOS_EINVAL;
  }
  uint8_t mask[kCpuSetBytes]{};
  uint64_t aff = cpu_online_mask();
  if (thread->affinity) aff &= thread->affinity;
  memcpy(mask, &aff, sizeof(aff));
  size_t n = len < kCpuSetBytes ? len : kCpuSetBytes;
  if (!UAccess::copyout(mask_uaddr, mask, n)) {
    return -DAVEOS_EFAULT;
  }
  return static_cast<int64_t>(kCpuMaskBytes);
}
