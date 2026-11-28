#pragma once

/*
 * Userland C++20 coroutine helpers for Subspace WaitAsync.
 * StatusTask is non-template (DaveCC mishandles templated promise_type
 * injected-class-names). PollAwaiter blocks in await_resume via poll(2).
 */

#include "status.h"

#include <chrono>
#include <coroutine>
#include <cstdint>
#include <utility>

#include <sys/poll.h>

namespace subspace::co20 {

struct [[nodiscard]] StatusTask {
  struct promise_type {
    Status result_ = Status::Ok();
    std::coroutine_handle<> continuation_{};

    StatusTask get_return_object() {
      return StatusTask(
          std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    struct FinalAwaiter {
      bool await_ready() const noexcept { return false; }
      std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> h) const noexcept {
        if (auto cont = h.promise().continuation_) {
          return cont;
        }
        return std::noop_coroutine();
      }
      void await_resume() const noexcept {}
    };
    FinalAwaiter final_suspend() noexcept { return {}; }
    void unhandled_exception() noexcept {}
    void return_value(Status s) { result_ = std::move(s); }
  };

  std::coroutine_handle<promise_type> handle_{};

  explicit StatusTask(std::coroutine_handle<promise_type> h) : handle_(h) {}
  ~StatusTask() {
    if (handle_) {
      handle_.destroy();
    }
  }
  StatusTask(const StatusTask&) = delete;
  StatusTask& operator=(const StatusTask&) = delete;
  StatusTask(StatusTask&& o) noexcept : handle_(o.handle_) { o.handle_ = {}; }
  StatusTask& operator=(StatusTask&& o) noexcept {
    if (this != &o) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = o.handle_;
      o.handle_ = {};
    }
    return *this;
  }

  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> caller) noexcept {
    handle_.promise().continuation_ = caller;
    return handle_;
  }
  Status await_resume() { return std::move(handle_.promise().result_); }

  Status Get() {
    handle_.resume();
    return std::move(handle_.promise().result_);
  }
};

/* Awaitable: poll |fd| for POLLIN. timeout_ms < 0 waits forever. */
struct PollAwaiter {
  int fd = -1;
  int timeout_ms = -1;
  int result_ = 0;

  bool await_ready() const noexcept {
    if (fd < 0) {
      return true;
    }
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    return ::poll(&p, 1, 0) > 0;
  }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  int await_resume() {
    if (fd < 0) {
      result_ = -1;
      return result_;
    }
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    result_ = ::poll(&p, 1, timeout_ms);
    return result_;
  }
};

inline int TimeoutMs(std::chrono::nanoseconds timeout) {
  if (timeout.count() <= 0) {
    return -1;
  }
  auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
  if (ms <= 0) {
    return 0;
  }
  if (ms > 0x7fffffff) {
    return 0x7fffffff;
  }
  return static_cast<int>(ms);
}

}  // namespace subspace::co20
