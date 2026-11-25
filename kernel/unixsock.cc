#include "unixsock.h"

#include "process.h"
#include "thread.h"

#include <new>
#include <string.h>

namespace {

void wake_one(Thread* t) {
  if (t != nullptr && t->state == THREAD_WAITING) {
    scheduler.wake(t);
  }
}

void set_result(Thread* t, int64_t result) {
  if (t != nullptr && t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
}

}  // namespace

std::unique_ptr<UnixSock> UnixSock::create() {
  return std::unique_ptr<UnixSock>(new (std::nothrow) UnixSock());
}

UnixSock::~UnixSock() { close_endpoints(); }

void UnixSock::close_endpoints() {
  if ((state_ == State::Bound || state_ == State::Listening) && listen_) {
    listen_->shutdown();
  }
  if (out_) {
    out_->detach_writer();
    out_.reset();
  }
  if (in_) {
    in_->detach_reader();
    in_.reset();
  }
  listen_.reset();
  state_ = State::Unbound;
}

void UnixSock::become_connected(KRefPtr<Pipe> out, KRefPtr<Pipe> in,
                                uint32_t peer_pid) {
  out_ = std::move(out);
  in_ = std::move(in);
  peer_pid_ = peer_pid;
  out_->attach_writer();
  in_->attach_reader();
  state_ = State::Connected;
  listen_.reset();
}

uint32_t UnixSock::mode() const { return VFS_S_IFSOCK | 0600; }

KStatus UnixSock::bind(std::string_view path) {
  if (state_ != State::Unbound || path.empty() ||
      path.size() >= DAVEOS_UNIX_PATH_MAX) {
    return kerr(KError::Inval);
  }
  auto listen = UnixListen::create();
  if (!listen) {
    return kerr(KError::Nomem);
  }

  Vnode* parent = nullptr;
  std::string_view name;
  Vnode* cwd =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  if (auto st = vfs.walk_parent(path, cwd, &parent, &name); !st) {
    return st;
  }
  if (parent == nullptr || parent->kind() != VnodeKind::Dir) {
    return kerr(KError::Inval);
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = Vnode::create(VnodeKind::Sock, name, nullptr, 0);
  if (!vn) {
    return kerr(KError::Nomem);
  }
  listen->attach_vnode(vn);
  vn->set_unix_listen(listen.get());
  if (auto st = parent->add_child(name, vn); !st) {
    vn->set_unix_listen(nullptr);
    listen->attach_vnode({});
    return st;
  }
  listen_ = std::move(listen);
  state_ = State::Bound;
  return kok();
}

KStatus UnixSock::listen(int backlog) {
  if ((state_ != State::Bound && state_ != State::Listening) || !listen_) {
    return kerr(KError::Inval);
  }
  if (auto st = listen_->start(backlog); !st) {
    return st;
  }
  state_ = State::Listening;
  return kok();
}

KResult<std::unique_ptr<UnixSock>> UnixSock::accept() {
  if (state_ != State::Listening || !listen_) {
    return kerr_t<std::unique_ptr<UnixSock>>(KError::Inval);
  }
  return listen_->accept();
}

KStatus UnixSock::connect(std::string_view path) {
  if (state_ != State::Unbound) {
    return kerr(KError::Inval);
  }
  Vnode* cwd =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  auto vn = vfs.lookup(path, cwd);
  if (!vn || vn->kind() != VnodeKind::Sock) {
    return kerr(KError::NotFound);
  }
  UnixListen* listen = vn->unix_listen();
  if (listen == nullptr) {
    return kerr(KError::NotFound);
  }
  return listen->connect(this);
}

KResult<int64_t> UnixSock::read(uintptr_t user_buf, size_t len) {
  if (state_ != State::Connected || !in_ || shut_rd_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return in_->read(user_buf, len);
}

KResult<int64_t> UnixSock::write(uintptr_t user_buf, size_t len) {
  if (state_ != State::Connected || !out_ || shut_wr_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return out_->write(user_buf, len);
}

KStatus UnixSock::send_file(File* file) {
  if (state_ != State::Connected || !out_ || shut_wr_) {
    return kerr(KError::Inval);
  }
  return out_->send_file(file);
}

KResult<File*> UnixSock::recv_file() {
  if (state_ != State::Connected || !in_ || shut_rd_) {
    return kerr_t<File*>(KError::Inval);
  }
  return in_->recv_file();
}

KStatus UnixSock::shutdown(int how) {
  if (state_ != State::Connected) {
    return kerr(KError::Inval);
  }
  if (how == DAVEOS_SHUT_RD || how == DAVEOS_SHUT_RDWR) {
    shut_rd_ = true;
    if (in_) {
      in_->detach_reader();
      in_.reset();
    }
  }
  if (how == DAVEOS_SHUT_WR || how == DAVEOS_SHUT_RDWR) {
    shut_wr_ = true;
    if (out_) {
      out_->detach_writer();
      out_.reset();
    }
  }
  return kok();
}

uint16_t UnixSock::poll(uint16_t events) const {
  if (state_ == State::Listening && listen_) {
    return listen_->poll(events);
  }
  if (state_ != State::Connected) {
    return 0;
  }
  uint16_t rev = 0;
  if (in_ && !shut_rd_) {
    rev |= in_->poll(false, events);
  } else if ((events & DAVEOS_POLLIN) != 0) {
    rev |= DAVEOS_POLLIN | DAVEOS_POLLHUP;
  }
  if (out_ && !shut_wr_) {
    rev |= out_->poll(true, events);
  } else if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT | DAVEOS_POLLERR;
  }
  return rev;
}

void UnixSock::poll_subscribe(PollWaiter* w) {
  if (state_ == State::Listening && listen_) {
    listen_->poll_subscribe(w);
    return;
  }
  if (in_) {
    in_->poll_subscribe(w);
  }
  if (out_) {
    out_->poll_subscribe(w);
  }
}

void UnixSock::poll_unsubscribe(PollWaiter* w) {
  if (state_ == State::Listening && listen_) {
    listen_->poll_unsubscribe(w);
    return;
  }
  if (in_) {
    in_->poll_unsubscribe(w);
  }
  if (out_) {
    out_->poll_unsubscribe(w);
  }
}

KRefPtr<UnixListen> UnixListen::create() {
  auto* l = new (std::nothrow) UnixListen();
  if (l == nullptr) {
    return {};
  }
  l->ref_ = 1;
  return KRefPtr<UnixListen>::adopt(l);
}

void UnixListen::ref() { ref_++; }

void UnixListen::put() {
  ref_--;
  if (ref_ <= 0) {
    delete this;
  }
}

UnixListen::~UnixListen() { shutdown(); }

void UnixListen::attach_vnode(KRefPtr<Vnode> vn) { vnode_ = std::move(vn); }

KStatus UnixListen::start(int backlog) {
  MutexGuard g(lock_);
  if (closed_) {
    return kerr(KError::Inval);
  }
  if (backlog < 1) {
    backlog = 1;
  }
  if (static_cast<size_t>(backlog) > DAVEOS_UNIX_BACKLOG_MAX) {
    backlog = static_cast<int>(DAVEOS_UNIX_BACKLOG_MAX);
  }
  backlog_ = backlog;
  listening_ = true;
  return kok();
}

void UnixListen::abort_pending(Pending* p) {
  if (p == nullptr) {
    return;
  }
  set_result(p->connector, -1);
  wake_one(p->connector);
  delete p;
}

std::unique_ptr<UnixSock> UnixListen::take_pending(Pending* p,
                                                   uint32_t server_pid,
                                                   bool wake_connector) {
  if (p == nullptr || p->client == nullptr || !p->a2b || !p->b2a) {
    abort_pending(p);
    return nullptr;
  }
  auto server = UnixSock::create();
  if (!server) {
    abort_pending(p);
    return nullptr;
  }
  KRefPtr<Pipe> a2b = p->a2b;
  KRefPtr<Pipe> b2a = p->b2a;
  p->client->become_connected(a2b, b2a, server_pid);
  server->become_connected(b2a, a2b, p->client_pid);
  if (wake_connector) {
    set_result(p->connector, 0);
    wake_one(p->connector);
  }
  delete p;
  return server;
}

void UnixListen::shutdown() {
  Thread* acc = nullptr;
  {
    MutexGuard g(lock_);
    if (closed_) {
      return;
    }
    closed_ = true;
    listening_ = false;
    for (Pending* p : pending_) {
      abort_pending(p);
    }
    pending_.clear();
    acc = accept_wait_;
    accept_wait_ = nullptr;
    accept_proc_ = nullptr;
    if (vnode_) {
      vnode_->set_unix_listen(nullptr);
      vnode_.reset();
    }
    pollers_.wake_all();
  }
  set_result(acc, -1);
  wake_one(acc);
}

uint16_t UnixListen::poll(uint16_t events) const {
  MutexGuard g(lock_);
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && !pending_.empty()) {
    rev |= DAVEOS_POLLIN;
  }
  if (closed_) {
    rev |= DAVEOS_POLLHUP;
  }
  return rev;
}

void UnixListen::poll_subscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.add(w);
}

void UnixListen::poll_unsubscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.remove(w);
}

KResult<std::unique_ptr<UnixSock>> UnixListen::accept() {
  Pending* got = nullptr;
  {
    MutexGuard g(lock_);
    if (closed_ || !listening_) {
      return kerr_t<std::unique_ptr<UnixSock>>(KError::Inval);
    }
    if (!pending_.empty()) {
      got = pending_.front();
      for (size_t i = 1; i < pending_.size(); i++) {
        pending_[i - 1] = pending_[i];
      }
      pending_.pop_back();
    } else if (accept_wait_ != nullptr || scheduler.current == nullptr ||
               Process::current == nullptr) {
      return kerr_t<std::unique_ptr<UnixSock>>(KError::Again);
    } else {
      accept_wait_ = scheduler.current;
      accept_proc_ = Process::current;
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<std::unique_ptr<UnixSock>>(KError::IoBlock);
    }
  }

  uint32_t server_pid =
      Process::current != nullptr ? Process::current->id : 0;
  auto server = take_pending(got, server_pid, true);
  if (!server) {
    return kerr_t<std::unique_ptr<UnixSock>>(KError::Nomem);
  }
  pollers_.wake_all();
  return server;
}

KStatus UnixListen::connect(UnixSock* client) {
  auto a2b = Pipe::create();
  auto b2a = Pipe::create();
  if (!a2b || !b2a) {
    return kerr(KError::Nomem);
  }

  auto* pending = new (std::nothrow) Pending();
  if (pending == nullptr) {
    return kerr(KError::Nomem);
  }
  pending->client = client;
  pending->a2b = std::move(a2b);
  pending->b2a = std::move(b2a);
  pending->client_pid =
      Process::current != nullptr ? Process::current->id : 0;

  Thread* acc = nullptr;
  Process* acc_proc = nullptr;
  Pending* for_accept = nullptr;

  {
    MutexGuard g(lock_);
    if (closed_ || !listening_) {
      delete pending;
      return kerr(KError::NotFound);
    }
    if (pending_.size() >= static_cast<size_t>(backlog_) &&
        accept_wait_ == nullptr) {
      delete pending;
      return kerr(KError::Again);
    }
    if (scheduler.current == nullptr || Process::current == nullptr) {
      delete pending;
      return kerr(KError::Again);
    }
    pending->connector = scheduler.current;

    if (accept_wait_ != nullptr) {
      acc = accept_wait_;
      acc_proc = accept_proc_;
      accept_wait_ = nullptr;
      accept_proc_ = nullptr;
      for_accept = pending;
    } else {
      scheduler.current->state = THREAD_WAITING;
      if (!pending_.try_emplace_back(pending)) {
        scheduler.current->state = THREAD_RUNNING;
        delete pending;
        return kerr(KError::Nomem);
      }
      pollers_.wake_all();
    }
  }

  if (for_accept != nullptr && acc != nullptr && acc_proc != nullptr) {
    uint32_t server_pid = acc_proc->id;
    auto server = take_pending(for_accept, server_pid, false);
    int64_t fd_result = -1;
    if (server) {
      auto f = File::open_unix(std::move(server));
      if (f) {
        auto installed = acc_proc->fds.adopt_file(f.release());
        if (installed) {
          fd_result = *installed;
        }
      }
    }
    set_result(acc, fd_result);
    wake_one(acc);
    return fd_result >= 0 ? kok() : kerr(KError::Nomem);
  }

  return kerr(KError::IoBlock);
}
