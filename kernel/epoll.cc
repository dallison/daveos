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
    if (kv.first != nullptr) {
      kv.first->put();
    }
  }
  items_.clear();
}

uint32_t Epoll::mode() const { return VFS_S_IFCHR | 0600; }

KStatus Epoll::add(File* file, uint32_t events, uint64_t data) {
  if (items_.find(file) != items_.end()) {
    return kerr(KError::Exist);
  }
  file->ref();
  auto [it, inserted] = items_.try_emplace(file, Item{events, data, true});
  if (!inserted) {
    file->put();
    return kerr(KError::Nomem);
  }
  (void)it;
  return kok();
}

KStatus Epoll::mod(File* file, uint32_t events, uint64_t data) {
  auto it = items_.find(file);
  if (it == items_.end()) {
    return kerr(KError::NotFound);
  }
  it->second.events = events;
  it->second.data = data;
  it->second.et_armed = true; /* Linux re-arms on MOD */
  return kok();
}

KStatus Epoll::del(File* file) {
  auto it = items_.find(file);
  if (it == items_.end()) {
    return kerr(KError::NotFound);
  }
  it->first->put();
  items_.erase(it);
  return kok();
}

int Epoll::gather(DaveEpollEvent* out, int maxevents) {
  if (out == nullptr || maxevents <= 0) {
    return 0;
  }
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

void Epoll::poll_subscribe_all(PollWaiter* waiters) {
  size_t i = 0;
  for (auto& kv : items_) {
    waiters[i].thread = scheduler.current;
    waiters[i].signaled = false;
    waiters[i].next = nullptr;
    kv.first->poll_subscribe(&waiters[i]);
    i++;
  }
}

void Epoll::poll_unsubscribe_all(PollWaiter* waiters) {
  size_t i = 0;
  for (auto& kv : items_) {
    kv.first->poll_unsubscribe(&waiters[i]);
    i++;
  }
}
