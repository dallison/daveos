#pragma once

#include <cstdint>

/* Linux-compatible poll event bits (subset). */
inline constexpr uint16_t DAVEOS_POLLIN = 0x0001;
inline constexpr uint16_t DAVEOS_POLLOUT = 0x0004;
inline constexpr uint16_t DAVEOS_POLLERR = 0x0008;
inline constexpr uint16_t DAVEOS_POLLHUP = 0x0010;
inline constexpr uint16_t DAVEOS_POLLNVAL = 0x0020;

/* Soft cap on poll() nfds (heap-backed; also bounded by RLIMIT_NOFILE). */
inline constexpr unsigned DAVEOS_POLL_MAX = 4096;

/* Matches Linux struct pollfd on LP64. */
struct DavePollFd {
  int32_t fd;
  int16_t events;
  int16_t revents;
};

/* select(2) bitmap — fds 0..FD_SETSIZE-1.
 * libcdaveos <davecc_daveos_syscalls.h> may already #define this. */
#ifndef DAVEOS_FD_SETSIZE
inline constexpr unsigned DAVEOS_FD_SETSIZE = 1024;
#endif

struct DaveFdSet {
  uint64_t bits[DAVEOS_FD_SETSIZE / 64];
};

inline constexpr bool dave_fd_isset(const DaveFdSet* set, int fd) {
  if (set == nullptr || fd < 0 || static_cast<unsigned>(fd) >= DAVEOS_FD_SETSIZE) {
    return false;
  }
  return (set->bits[static_cast<unsigned>(fd) / 64] &
          (uint64_t{1} << (static_cast<unsigned>(fd) % 64))) != 0;
}

inline void dave_fd_set(DaveFdSet* set, int fd) {
  if (set == nullptr || fd < 0 || static_cast<unsigned>(fd) >= DAVEOS_FD_SETSIZE) {
    return;
  }
  set->bits[static_cast<unsigned>(fd) / 64] |=
      uint64_t{1} << (static_cast<unsigned>(fd) % 64);
}

inline void dave_fd_zero(DaveFdSet* set) {
  if (set == nullptr) {
    return;
  }
  for (unsigned i = 0; i < DAVEOS_FD_SETSIZE / 64; i++) {
    set->bits[i] = 0;
  }
}

struct DaveTimeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

/* epoll_ctl ops */
inline constexpr int DAVEOS_EPOLL_CTL_ADD = 1;
inline constexpr int DAVEOS_EPOLL_CTL_DEL = 2;
inline constexpr int DAVEOS_EPOLL_CTL_MOD = 3;

/* Same bits as poll for the events we care about. */
inline constexpr uint32_t DAVEOS_EPOLLIN = DAVEOS_POLLIN;
inline constexpr uint32_t DAVEOS_EPOLLOUT = DAVEOS_POLLOUT;
inline constexpr uint32_t DAVEOS_EPOLLERR = DAVEOS_POLLERR;
inline constexpr uint32_t DAVEOS_EPOLLHUP = DAVEOS_POLLHUP;
/* Edge-triggered: report once until the fd goes idle then ready again. */
inline constexpr uint32_t DAVEOS_EPOLLET = 1u << 31;

/* Matches Linux struct epoll_event on aarch64 (events + pad + u64 data). */
struct DaveEpollEvent {
  uint32_t events;
  uint32_t pad;
  uint64_t data;
};

/* Soft cap on epoll_wait maxevents (interest list itself is unbounded). */
inline constexpr unsigned DAVEOS_EPOLL_WAIT_MAX = 1024;

