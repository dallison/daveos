#include "epoll.h"

#include "file.h"
#include "poll_wait.h"
#include "sched.h"
#include "thread.h"

#include <new>

std::unique_ptr<Epoll> Epoll::create() {
  return std::unique_ptr<Epoll>(new (std::nothrow) Epoll());
}

Epoll::~Epoll() {
  for (auto& kv : items_) {
    unlink(kv.first, kv.second.watch);
  }
  items_.clear();
}

void Epoll::unlink(File* file, EpollWatch& watch) {
  auto** link = &file->watches_;
  while (*link && *link != &watch) link = &(*link)->next;
  if (*link) *link = watch.next;
}

uint32_t Epoll::mode() const { return VFS_S_IFCHR | 0600; }

size_t Epoll::nitems() const {
  MutexGuard g(lock_);
  return items_.size();
}

void Epoll::wake_ctl_locked() { ctl_pollers_.wake_all(); }

KStatus Epoll::add(File* file, uint32_t events, uint64_t data) {
  /*
   * Linux returns EEXIST when `file` is already in the interest list.
   * co::CoroutineScheduler tracks waiters by fd number while DaveOS keys
   * by File*: after close()+fd reuse the userspace map can think the fd is
   * new while the old File* was already dropped, or the reverse — ADD then
   * races with a stale registration. Treat ADD of an existing File* as MOD
   * so Capcom/StageZero do not abort on "epoll_ctl add 2 failed".
   */
  MutexGuard g(lock_);
  auto existing = items_.find(file);
  if (existing != items_.end()) {
    existing->second.events = events;
    existing->second.data = data;
    existing->second.et_armed = true;
    wake_ctl_locked();
    return kok();
  }
  auto [it, inserted] = items_.try_emplace(file, Item{events, data, true});
  if (!inserted) {
    return kerr(KError::Nomem);
  }
  it->second.watch = EpollWatch{this, file->watches_};
  file->watches_ = &it->second.watch;
  wake_ctl_locked();
  return kok();
}

KStatus Epoll::mod(File* file, uint32_t events, uint64_t data) {
  MutexGuard g(lock_);
  auto it = items_.find(file);
  if (it == items_.end()) {
    return kerr(KError::NotFound);
  }
  it->second.events = events;
  it->second.data = data;
  it->second.et_armed = true; /* Linux re-arms on MOD */
  wake_ctl_locked();
  return kok();
}

KStatus Epoll::del(File* file) {
  MutexGuard g(lock_);
  auto it = items_.find(file);
  if (it == items_.end()) {
    /* Idempotent: close() already drops File* from every epoll, and co may
     * still EPOLL_CTL_DEL when leaving Wait. Returning NotFound made Capcom
     * abort (libc maps all errors to -1 / EIO, not ENOENT). */
    return kok();
  }
  unlink(file, it->second.watch);
  items_.erase(it);
  wake_ctl_locked();
  return kok();
}

int Epoll::gather(DaveEpollEvent* out, int maxevents) {
  if (out == nullptr || maxevents <= 0) {
    return 0;
  }
  MutexGuard g(lock_);
  int n = 0;
  for (auto& kv : items_) {
    if (n >= maxevents) {
      break;
    }
    File* file = kv.first;
    Item& it = kv.second;
    /* EPOLLET lives in bit 31; uint16_t interest bits only. */
    uint16_t want = static_cast<uint16_t>(it.events);
    uint16_t got = file->poll(want);
    const bool et = (it.events & DAVEOS_EPOLLET) != 0;
    if (et) {
      if (got == 0) {
        it.et_armed = true;
        continue;
      }
      if (!it.et_armed) {
        continue;
      }
      it.et_armed = false;
    } else if (got == 0) {
      continue;
    }
    out[n].events = got;
    out[n].pad = 0;
    out[n].data = it.data;
    n++;
  }
  return n;
}

size_t Epoll::snapshot_files(File** out, size_t cap) {
  MutexGuard g(lock_);
  size_t i = 0;
  for (auto& kv : items_) {
    if (i < cap && out != nullptr && kv.first != nullptr) {
      kv.first->ref();
      ++kv.first->poll_pins_;
      out[i] = kv.first;
    }
    i++;
  }
  return i;
}

void Epoll::poll_subscribe_snapshot(PollWaiter* waiters, File** files,
                                    size_t n) {
  for (size_t i = 0; i < n; i++) {
    waiters[i].thread = scheduler.current;
    waiters[i].signaled = false;
    waiters[i].next = nullptr;
    if (files[i] != nullptr) {
      files[i]->poll_subscribe(waiters[i]);
    }
  }
}

void Epoll::poll_unsubscribe_snapshot(PollWaiter* waiters, File** files,
                                      size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (files[i] != nullptr) {
      files[i]->poll_unsubscribe(waiters[i]);
    }
  }
}

void Epoll::ctl_subscribe(PollWaiter& w) {
  MutexGuard g(lock_);
  w.thread = scheduler.current;
  w.signaled = false;
  w.next = nullptr;
  ctl_pollers_.add(&w);
}

void Epoll::ctl_unsubscribe(PollWaiter& w) {
  MutexGuard g(lock_);
  ctl_pollers_.remove(&w);
}
