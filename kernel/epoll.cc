#include "epoll.h"

#include "poll_wait.h"
#include "thread.h"
#include "vfs.h"

#include <new>

std::unique_ptr<Epoll> Epoll::create() {
  return std::unique_ptr<Epoll>(new (std::nothrow) Epoll());
}

Epoll::~Epoll() {
  for (auto& it : items_) {
    if (it.file != nullptr) {
      it.file->put();
      it.file = nullptr;
    }
  }
}

uint32_t Epoll::mode() const { return VFS_S_IFCHR | 0600; }

KStatus Epoll::add(File* file, uint32_t events, uint64_t data) {
  for (const auto& it : items_) {
    if (it.file == file) {
      return kerr(KError::Exist);
    }
  }
  if (items_.size() >= items_.capacity()) {
    return kerr(KError::Nomem);
  }
  file->ref();
  items_.push_back(Item{file, events, data, true});
  return kok();
}

KStatus Epoll::mod(File* file, uint32_t events, uint64_t data) {
  for (auto& it : items_) {
    if (it.file == file) {
      it.events = events;
      it.data = data;
      it.et_armed = true; /* Linux re-arms on MOD */
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

KStatus Epoll::del(File* file) {
  for (size_t i = 0; i < items_.size(); i++) {
    if (items_[i].file == file) {
      items_[i].file->put();
      items_[i] = items_.back();
      items_.pop_back();
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

int Epoll::gather(DaveEpollEvent* out, int maxevents) {
  if (out == nullptr || maxevents <= 0) {
    return 0;
  }
  int n = 0;
  for (auto& it : items_) {
    if (n >= maxevents) {
      break;
    }
    /* EPOLLET lives in bit 31; uint16_t interest bits only. */
    uint16_t want = static_cast<uint16_t>(it.events);
    uint16_t got = it.file->poll(want);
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
  for (size_t i = 0; i < items_.size(); i++) {
    waiters[i].thread = scheduler.current;
    waiters[i].signaled = false;
    waiters[i].next = nullptr;
    items_[i].file->poll_subscribe(&waiters[i]);
  }
}

void Epoll::poll_unsubscribe_all(PollWaiter* waiters) {
  for (size_t i = 0; i < items_.size(); i++) {
    items_[i].file->poll_unsubscribe(&waiters[i]);
  }
}
