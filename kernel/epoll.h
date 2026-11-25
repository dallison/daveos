#ifndef DAVEOS_EPOLL_H_
#define DAVEOS_EPOLL_H_

#include "kresult.h"
#include "poll.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>

class File;

/*
 * Interest-list multiplexer. Level-triggered only (no EPOLLET yet).
 * Items hold a ref on the open-file description.
 */
class Epoll {
 public:
  [[nodiscard]] static std::unique_ptr<Epoll> create();
  ~Epoll();

  Epoll(const Epoll&) = delete;
  Epoll& operator=(const Epoll&) = delete;

  [[nodiscard]] KStatus add(File* file, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus mod(File* file, uint32_t events, uint64_t data)
      pre(file != nullptr);
  [[nodiscard]] KStatus del(File* file) pre(file != nullptr);

  /* Fill up to maxevents ready entries; returns count. */
  [[nodiscard]] int gather(DaveEpollEvent* out, int maxevents) const
      pre(out != nullptr || maxevents <= 0)
      pre(maxevents <= static_cast<int>(DAVEOS_EPOLL_MAX));

 private:
  Epoll() = default;

  struct Item {
    File* file = nullptr;
    uint32_t events = 0;
    uint64_t data = 0;
  };

  std::inplace_vector<Item, DAVEOS_EPOLL_MAX> items_;
};

static_assert(KernelObject<Epoll>);

#endif /* DAVEOS_EPOLL_H_ */
