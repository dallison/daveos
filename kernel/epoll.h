#pragma once

#include "device.h"
#include "kresult.h"
#include "poll.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>

class File;

struct PollWaiter;

/*
 * Interest-list multiplexer. Supports level- and edge-triggered (EPOLLET).
 * Items hold a ref on the open-file description.
 */
class Epoll : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<Epoll> create();
  ~Epoll() override;

  Epoll(const Epoll&) = delete;
  Epoll& operator=(const Epoll&) = delete;

  [[nodiscard]] KStatus add(File* file, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus mod(File* file, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus del(File* file) pre(file != nullptr);

  /* Fill up to maxevents ready entries; returns count. May clear ET arm. */
  [[nodiscard]] int gather(DaveEpollEvent* out, int maxevents)
      pre(out != nullptr || maxevents <= 0)
      pre(maxevents <= static_cast<int>(DAVEOS_EPOLL_MAX));

  [[nodiscard]] size_t nitems() const { return items_.size(); }

  /* Register/unregister one PollWaiter per interest item (stack array). */
  void poll_subscribe_all(PollWaiter* waiters) pre(waiters != nullptr);
  void poll_unsubscribe_all(PollWaiter* waiters) pre(waiters != nullptr);

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] Epoll* as_epoll() override { return this; }

 private:
  Epoll() = default;

  struct Item {
    File* file = nullptr;
    uint32_t events = 0;
    uint64_t data = 0;
    /* EPOLLET: true until an event is delivered while ready. */
    bool et_armed = true;
  };

  std::inplace_vector<Item, DAVEOS_EPOLL_MAX> items_;
};

