#include "epoll.h"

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

KStatus Epoll::add(File* file, uint32_t events, uint64_t data) {
  if (file == nullptr) {
    return kerr(KError::Inval);
  }
  for (const auto& it : items_) {
    if (it.file == file) {
      return kerr(KError::Exist);
    }
  }
  if (items_.size() >= items_.capacity()) {
    return kerr(KError::Nomem);
  }
  file->ref();
  items_.push_back(Item{file, events, data});
  return kok();
}

KStatus Epoll::mod(File* file, uint32_t events, uint64_t data) {
  if (file == nullptr) {
    return kerr(KError::Inval);
  }
  for (auto& it : items_) {
    if (it.file == file) {
      it.events = events;
      it.data = data;
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

KStatus Epoll::del(File* file) {
  if (file == nullptr) {
    return kerr(KError::Inval);
  }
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

int Epoll::gather(DaveEpollEvent* out, int maxevents) const {
  if (out == nullptr || maxevents <= 0) {
    return 0;
  }
  int n = 0;
  for (const auto& it : items_) {
    if (n >= maxevents) {
      break;
    }
    uint16_t want = static_cast<uint16_t>(it.events);
    uint16_t got = it.file->poll(want);
    if (got == 0) {
      continue;
    }
    out[n].events = got;
    out[n].pad = 0;
    out[n].data = it.data;
    n++;
  }
  return n;
}
