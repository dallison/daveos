#include "aio.h"

#include "daveos_syscalls.h"
#include "file.h"
#include "irqsave.h"
#include "kresult.h"
#include "process.h"
#include "spinlock.h"
#include "thread.h"
#include "trapframe.h"
#include "uaccess.h"
#include "vmm.h"

#include <new>
#include <stdint.h>

namespace {

constexpr int kQueue = 8;

struct Job {
  uint32_t pid = 0;
  KRefPtr<Process> proc;
  int writing = 0;
  int reqprio = 0;
  uintptr_t buf = 0;
  size_t len = 0;
  size_t off = 0;
  uintptr_t state_u = 0;
  uintptr_t error_u = 0;
  uintptr_t result_u = 0;
  KRefPtr<File> file;
};

/* Heap, not a global: Job holds a KRefPtr, and boot does not run constructors. */
Job* g_q = nullptr;
int g_head = 0;
int g_count = 0;
Thread* g_waiter = nullptr;
bool g_started = false;
TicketLock g_lock;

static_assert(sizeof(DaveOsAioReq) == 64,
              "aio request is four ints and six u64s");

bool job_live(Job const& job) {
  Process* p = Process::find(job.pid);
  return job.proc && p == job.proc.get() && p->state == PROC_LIVE &&
         p->as.root != nullptr;
}

void write_word(Process* p, uintptr_t addr, void const* src, size_t n) {
  if (p == nullptr || addr == 0) {
    return;
  }
  (void)UAccess::copyout_process(p, addr, src, n);
}

void aio_finish(Job& job, int err, int64_t result, int state) {
  if (!job_live(job)) {
    return;
  }
  Process* p = job.proc.get();
  Thread* self = scheduler.current;
  Process* prev = self != nullptr ? self->proc : nullptr;
  if (self != nullptr) {
    self->proc = p;
  }
  Process::current = p;
  p->as.activate();
  write_word(p, job.error_u, &err, sizeof(err));
  write_word(p, job.result_u, &result, sizeof(result));
  write_word(p, job.state_u, &state, sizeof(state));
  (void)Process::addr_wake(job.state_u, 1);
  if (self != nullptr) {
    self->proc = prev;
  }
  if (prev != nullptr && prev->state == PROC_LIVE && prev->as.root != nullptr) {
    Process::current = prev;
    prev->as.activate();
  } else {
    Process::current = nullptr;
    AddrSpace::activate_kernel();
  }
}

void aio_run(Job& job) {
  if (!job_live(job) || !job.file) {
    return;
  }
  Process* p = job.proc.get();
  int32_t state = 0;
  if (!UAccess::copyin_process(p, &state, job.state_u, sizeof(state))) {
    return;
  }
  /* Userspace cancel wins while the job is still queued. */
  if (state == 4) {
    aio_finish(job, 0, 0, 4);
    return;
  }
  if (state != 1) {
    return;
  }
  state = 2;
  write_word(p, job.state_u, &state, sizeof(state));

  Thread* self = scheduler.current;
  Process* prev = self != nullptr ? self->proc : nullptr;
  if (self != nullptr) {
    self->proc = p;
  }
  Process::current = p;
  p->as.activate();
  KResult<int64_t> r = int64_t{0};
  if (job.writing == 2 || job.writing == 3) {
    if (auto st = job.file->sync_now(); !st) {
      r = kerr_t<int64_t>(st.error());
    }
  } else if (job.writing == 1) {
    r = job.file->pwrite(job.buf, job.len, job.off);
  } else {
    r = job.file->pread(job.buf, job.len, job.off);
  }
  if (self != nullptr) {
    self->proc = prev;
  }
  if (prev != nullptr && prev->state == PROC_LIVE && prev->as.root != nullptr) {
    Process::current = prev;
    prev->as.activate();
  } else {
    Process::current = nullptr;
    AddrSpace::activate_kernel();
  }

  if (!job_live(job)) {
    return;
  }
  int32_t now = 0;
  if (UAccess::copyin_process(p, &now, job.state_u, sizeof(now)) &&
      now == 4) {
    aio_finish(job, 0, 0, 4);
    return;
  }
  int err = 0;
  int64_t result = 0;
  if (!r) {
    if (r.error() == KError::IoBlock || r.error() == KError::Intr) {
      err = DAVEOS_EIO;
    } else {
      int64_t neg = kerror_to_errno(r.error());
      err = neg < 0 ? static_cast<int>(-neg) : DAVEOS_EIO;
    }
    result = -1;
  } else {
    result = *r;
  }
  aio_finish(job, err, result, 3);
}

void aio_worker(void*) {
  for (;;) {
    Job job;
    {
      /* IRQs stay masked until thread_block so a tick cannot preempt a
       * thread that is already WAITING. The ticket covers the other CPUs. */
      IrqSave irq;
      g_lock.lock();
      while (g_count == 0) {
        g_waiter = scheduler.current;
        scheduler.current->state = THREAD_WAITING;
        g_lock.unlock();
        thread_block();
        g_lock.lock();
      }
      int pick = 0;
      for (int i = 1; i < g_count; i++) {
        int const a = (g_head + i) % kQueue;
        int const b = (g_head + pick) % kQueue;
        if (g_q[a].reqprio < g_q[b].reqprio) {
          pick = i;
        }
      }
      int const slot = (g_head + pick) % kQueue;
      job = std::move(g_q[slot]);
      g_q[slot] = {};
      if (pick == 0) {
        g_head = (g_head + 1) % kQueue;
      } else {
        /* Compact the hole so the ring stays contiguous from g_head. */
        for (int i = pick; i < g_count - 1; i++) {
          int const dst = (g_head + i) % kQueue;
          int const src = (g_head + i + 1) % kQueue;
          g_q[dst] = std::move(g_q[src]);
          g_q[src] = {};
        }
      }
      g_count--;
      g_lock.unlock();
    }
    aio_run(job);
  }
}

bool ensure_worker() {
  if (g_q == nullptr) {
    Job* created = new (std::nothrow) Job[kQueue]();
    if (created == nullptr) {
      return false;
    }
    IrqSave irq;
    g_lock.lock();
    if (g_q == nullptr) {
      g_q = created;
      created = nullptr;
    }
    g_lock.unlock();
    delete[] created;
  }
  bool start = false;
  {
    IrqSave irq;
    g_lock.lock();
    if (!g_started) {
      g_started = true;
      start = true;
    }
    g_lock.unlock();
  }
  if (!start) {
    return true;
  }
  void* stack = thread_alloc_kstack();
  if (stack == nullptr) {
    IrqSave irq;
    g_lock.lock();
    g_started = false;
    g_lock.unlock();
    return false;
  }
  if (auto st = scheduler.create("aio", aio_worker, nullptr, 16, stack,
                                 THREAD_KSTACK_SIZE);
      !st) {
    thread_free_kstack(stack);
    IrqSave irq;
    g_lock.lock();
    g_started = false;
    g_lock.unlock();
    return false;
  }
  return true;
}

}  // namespace

bool aio_init() { return ensure_worker(); }

int64_t aio_submit(TrapFrame* tf, uintptr_t req_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr || req_uaddr == 0) {
    return -DAVEOS_EINVAL;
  }
  DaveOsAioReq req{};
  if (!UAccess::copyin(&req, req_uaddr, sizeof(req))) {
    return -DAVEOS_EFAULT;
  }
  if (req.fd < 0 || req.state == 0 || req.error == 0 || req.result == 0 ||
      req.writing < 0 || req.writing > 3 ||
      ((req.writing == 0 || req.writing == 1) && req.len != 0 && req.buf == 0) ||
      (req.off >> 63) != 0) {
    return -DAVEOS_EINVAL;
  }
  File* raw = Process::current->fds.file(req.fd);
  if (raw == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (req.writing == 0 || req.writing == 1) {
    if (!raw->seekable()) {
      return -DAVEOS_ESPIPE;
    }
  }
  if (!ensure_worker()) {
    return -DAVEOS_ENOMEM;
  }
  KRefPtr<File> held = KRefPtr<File>::share(raw);
  Thread* wake = nullptr;
  {
    IrqSave irq;
    g_lock.lock();
    if (g_count >= kQueue) {
      g_lock.unlock();
      return -DAVEOS_EAGAIN;
    }
    int const slot = (g_head + g_count) % kQueue;
    Job& job = g_q[slot];
    job = {};
    job.pid = Process::current->id;
    job.proc = KRefPtr<Process>::share(Process::current);
    job.writing = req.writing;
    job.reqprio = req.reqprio;
    job.buf = static_cast<uintptr_t>(req.buf);
    job.len = static_cast<size_t>(req.len);
    job.off = static_cast<size_t>(req.off);
    job.state_u = static_cast<uintptr_t>(req.state);
    job.error_u = static_cast<uintptr_t>(req.error);
    job.result_u = static_cast<uintptr_t>(req.result);
    job.file = std::move(held);
    g_count++;
    wake = g_waiter;
    g_waiter = nullptr;
    g_lock.unlock();
  }
  if (wake != nullptr) {
    scheduler.wake(*wake);
  }
  return 0;
}
