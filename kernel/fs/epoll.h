#pragma once

#include "device.h"
#include "kresult.h"
#include "mutex.h"
#include "poll.h"
#include "poll_wait.h"

#include <cstdint>
#include <map>
#include <memory>

class File;
class Epoll;

// A watch lives in the epoll map. The reverse list on the file lets the
// last close find every interested epoll, even in a different process.
struct EpollWatch {
  Epoll* owner = nullptr;
  EpollWatch* next = nullptr;
  int fd = -1;
};

/*
 * Interest-list multiplexer. Supports level- and edge-triggered (EPOLLET).
 * Each (open file description, descriptor number) has its own interest.
 * Only wait snapshots pin files.
 */
class Epoll : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<Epoll> create();
  ~Epoll() override;

  Epoll(const Epoll&) = delete;
  Epoll& operator=(const Epoll&) = delete;

  [[nodiscard]] KStatus add(File* file, int fd, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus mod(File* file, int fd, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus del(File* file, int fd) pre(file != nullptr);

  /* Fill up to maxevents ready entries; returns count. May clear ET arm. */
  [[nodiscard]] int gather(DaveEpollEvent* out, int maxevents)
      pre(out != nullptr || maxevents <= 0);

  [[nodiscard]] size_t nitems() const;

  /*
   * Copy the current interest File*s into `out`, taking a pin on each.
   * Returns the live item count, which may exceed `cap` if the list grew.
   * The caller must put_poll_pin() every stored File* and retry when the
   * return value is larger than `cap`.
   */
  [[nodiscard]] size_t snapshot_files(File** out, size_t cap);

  /* Subscribe/unsubscribe one waiter per snapshotted File*. */
  void poll_subscribe_snapshot(PollWaiter* waiters, File** files, size_t n)
      pre(n == 0 || (waiters != nullptr && files != nullptr));
  void poll_unsubscribe_snapshot(PollWaiter* waiters, File** files, size_t n)
      pre(n == 0 || (waiters != nullptr && files != nullptr));

  /* Wake an epoll_wait sleeper when the interest list itself changes. */
  void ctl_subscribe(PollWaiter& w);
  void ctl_unsubscribe(PollWaiter& w);

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] Epoll* as_epoll() override { return this; }

 private:
  Epoll() = default;

  void wake_ctl_locked();
  void unlink(File* file, EpollWatch& watch);

  struct Item {
    uint32_t events = 0;
    uint64_t data = 0;
    /* EPOLLET: true until an event is delivered while ready. */
    bool et_armed = true;
    EpollWatch watch{};
  };

  struct Key {
    File* file;
    int fd;
    bool operator<(const Key& other) const {
      if (file == other.file) return fd < other.fd;
      return reinterpret_cast<uintptr_t>(file) < reinterpret_cast<uintptr_t>(other.file);
    }
  };
  mutable Mutex lock_;
  std::map<Key, Item> items_;
  PollWaitQueue ctl_pollers_;
};
