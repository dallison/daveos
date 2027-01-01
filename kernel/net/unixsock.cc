#include "unixsock.h"

#include "file.h"
#include "irqsave.h"
#include "landlock.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"

#include <atomic>
#include <new>
#include <vector>
#include <string.h>

namespace {

std::atomic<uint64_t> next_listener_id{1};

void wake_one(Thread* t) {
  if (t != nullptr) {
    scheduler.wake(*t);
  }
}

SocketCredentials current_cred() {
  Process* p = Process::current;
  return p ? SocketCredentials::capture(p, true)
           : SocketCredentials{0, UINT32_MAX, UINT32_MAX};
}

void set_result(Thread* t, int64_t result) {
  if (t == nullptr) {
    return;
  }
  thread_complete_io(*t, result);
}

bool addr_eq(const UnixAddr& a, const UnixAddr& b) {
  return a.abstract == b.abstract && a.len == b.len &&
         memcmp(a.bytes, b.bytes, a.len) == 0;
}

struct AbsSlot {
  UnixAddr addr{};
  KRefPtr<NetNamespace> net;
  UnixListen* listen = nullptr;
  UnixSock* dgram = nullptr;
};

std::vector<AbsSlot> g_abs;

AbsSlot* abs_find_slot(const UnixAddr& addr) {
  for (AbsSlot& s : g_abs) {
    if (s.net.get() == Ns::current_net() && addr_eq(s.addr, addr)) {
      return &s;
    }
  }
  return nullptr;
}

}  // namespace

KStatus UnixSock::abs_bind_listen(const UnixAddr& addr, UnixListen* ln) {
  if (ln == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  if (abs_find_slot(addr) != nullptr) {
    return kerr(KError::Exist);
  }
  size_t const before = g_abs.size();
  AbsSlot slot{};
  slot.net = KRefPtr<NetNamespace>::share(Ns::current_net());
  slot.addr = addr;
  slot.listen = ln;
  g_abs.push_back(slot);
  if (g_abs.size() != before + 1) {
    return kerr(KError::Nomem);
  }
  return kok();
}

KStatus UnixSock::abs_bind_dgram(const UnixAddr& addr, UnixSock* sock) {
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  if (abs_find_slot(addr) != nullptr) {
    return kerr(KError::Exist);
  }
  size_t const before = g_abs.size();
  AbsSlot slot{};
  slot.net = KRefPtr<NetNamespace>::share(Ns::current_net());
  slot.addr = addr;
  slot.dgram = sock;
  g_abs.push_back(slot);
  if (g_abs.size() != before + 1) {
    return kerr(KError::Nomem);
  }
  return kok();
}

void UnixSock::abs_unbind_listen(UnixListen* listen) {
  IrqSave lock;
  for (size_t i = 0; i < g_abs.size(); i++) {
    if (g_abs[i].listen == listen) {
      g_abs.erase(g_abs.begin() + static_cast<std::ptrdiff_t>(i));
      return;
    }
  }
}

void UnixSock::abs_unbind_dgram(UnixSock* sock) {
  IrqSave lock;
  for (size_t i = 0; i < g_abs.size(); i++) {
    if (g_abs[i].dgram == sock) {
      g_abs.erase(g_abs.begin() + static_cast<std::ptrdiff_t>(i));
      return;
    }
  }
}

KRefPtr<UnixListen> UnixSock::abs_find_listen(const UnixAddr& addr) {
  IrqSave lock;
  AbsSlot* s = abs_find_slot(addr);
  return KRefPtr<UnixListen>::share(s != nullptr ? s->listen : nullptr);
}

UnixSock* UnixSock::abs_find_dgram(const UnixAddr& addr) {
  IrqSave lock;
  AbsSlot* s = abs_find_slot(addr);
  return s != nullptr ? s->dgram : nullptr;
}

std::unique_ptr<UnixSock> UnixSock::create(Kind kind) {
  auto sock = std::unique_ptr<UnixSock>(new (std::nothrow) UnixSock(kind));
  if (!sock || kind != Kind::Dgram) {
    return sock;
  }
  /* One unreliable packet channel anyone can publish into. The socket
   * holds both ends so the pipe stays open until this socket closes. */
  sock->in_ = Pipe::create_socket(DAVEOS_UNIX_DGRAM_BUDGET, /*reliable=*/false,
                                  /*packet=*/true);
  if (!sock->in_) {
    return {};
  }
  sock->in_->attach_reader();
  sock->in_->attach_writer();
  sock->in_reader_ = true;
  sock->in_writer_ = true;
  return sock;
}

KStatus UnixSock::make_stream_pair(std::unique_ptr<UnixSock>* a,
                                   std::unique_ptr<UnixSock>* b) {
  auto left = create(Kind::Stream);
  auto right = create(Kind::Stream);
  auto a2b = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                /*packet=*/false);
  auto b2a = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                /*packet=*/false);
  if (!left || !right || !a2b || !b2a) {
    return kerr(KError::Nomem);
  }
  auto cred = current_cred();
  left->become_connected(a2b, b2a, cred);
  right->become_connected(b2a, a2b, cred);
  *a = std::move(left);
  *b = std::move(right);
  return kok();
}

KStatus UnixSock::make_dgram_pair(std::unique_ptr<UnixSock>* a,
                                  std::unique_ptr<UnixSock>* b) {
  auto left = create(Kind::Dgram);
  auto right = create(Kind::Dgram);
  if (!left || !right) {
    return kerr(KError::Nomem);
  }
  left->peer_dgram_ = right.get();
  right->peer_dgram_ = left.get();
  left->out_ = right->in_;
  right->out_ = left->in_;
  left->peer_cred_ = current_cred();
  right->peer_cred_ = left->peer_cred_;
  left->state_ = State::Connected;
  right->state_ = State::Connected;
  *a = std::move(left);
  *b = std::move(right);
  return kok();
}

KStatus UnixSock::make_seqpacket_pair(std::unique_ptr<UnixSock>* a,
                                      std::unique_ptr<UnixSock>* b) {
  auto left = create(Kind::Seqpacket);
  auto right = create(Kind::Seqpacket);
  auto a2b = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                /*packet=*/true);
  auto b2a = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                /*packet=*/true);
  if (!left || !right || !a2b || !b2a) {
    return kerr(KError::Nomem);
  }
  auto cred = current_cred();
  left->become_connected(a2b, b2a, cred);
  right->become_connected(b2a, a2b, cred);
  *a = std::move(left);
  *b = std::move(right);
  return kok();
}

void UnixSock::notify_peer_closed() {
  Thread* waiter = nullptr;
  {
    MutexGuard g(dgram_lock_);
    peer_closed_ = true;
    waiter = dgram_wait_;
    dgram_wait_ = nullptr;
    dgram_proc_ = nullptr;
    dgram_pollers_.wake_all();
  }
  set_result(waiter, 0);
  wake_one(waiter);
}

UnixSock::~UnixSock() { close_endpoints(); }

void UnixSock::close_endpoints() {
  if (is_conn()) {
    if ((state_ == State::Bound || state_ == State::Listening) && listen_) {
      listen_->shutdown();
    }
    listen_.reset();
  }
  /* Detach the ends this socket attached. A blocked peer wakes with EOF
   * or EPIPE. A dgram's inbound pipe also has a placeholder writer so it
   * does not look closed while the socket is still open. */
  if (out_ && out_writer_) {
    out_->detach_writer();
  }
  if (in_ && in_reader_) {
    in_->detach_reader();
  }
  if (in_ && in_writer_) {
    in_->detach_writer();
  }
  out_writer_ = false;
  in_reader_ = false;
  in_writer_ = false;
  out_.reset();
  in_.reset();
  pending_sender_ = 0;
  pending_fd_ = -1;
  if (kind_ != Kind::Stream) {
    unbind_path();
    if (local_.abstract) {
      abs_unbind_dgram(this);
      local_ = UnixAddr{};
    }
    UnixSock* peer = peer_dgram_;
    if (peer != nullptr && peer->peer_dgram_ == this) {
      peer->peer_dgram_ = nullptr;
    }
    peer_dgram_ = nullptr;
    Thread* waiter = nullptr;
    File* scm = nullptr;
    {
      MutexGuard g(dgram_lock_);
      waiter = dgram_wait_;
      dgram_wait_ = nullptr;
      dgram_proc_ = nullptr;
      for (auto& m : inbox_) {
        if (m.scm != nullptr) {
          m.scm->put();
          m.scm = nullptr;
        }
      }
      inbox_.clear();
      inbox_bytes_ = 0;
      scm = pending_scm_;
      pending_scm_ = nullptr;
      dgram_pollers_.wake_all();
    }
    if (scm != nullptr) {
      scm->put();
    }
    set_result(waiter, -1);
    wake_one(waiter);
  }
  state_ = State::Unbound;
}

void UnixSock::unbind_path() {
  if (bind_vn_) {
    bind_vn_->set_unix_dgram(nullptr);
    bind_vn_->set_unix_listen(nullptr);
    bind_vn_.reset();
  }
}

void UnixSock::become_connected(const KRefPtr<Pipe>& out,
                                const KRefPtr<Pipe>& in,
                                const SocketCredentials& peer) {
  out->attach_writer();
  in->attach_reader();
  IrqSave irq;
  out_ = out;
  in_ = in;
  peer_cred_ = peer;
  has_peer_addr_ = true;
  out_writer_ = true;
  in_reader_ = true;
  state_ = State::Connected;
  listen_.reset();
  poll_wake_list(unconnected_pollers_.take_all());
}

uint32_t UnixSock::mode() const { return VFS_S_IFSOCK | 0600; }

KStatus UnixSock::bind_pathname(const UnixAddr& addr) {
  Vnode* parent = nullptr;
  std::string_view name;
  Vnode* cwd =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  if (auto st = vfs.walk_parent(addr.view(), cwd, &parent, &name); !st) {
    return st;
  }
  if (parent == nullptr || parent->kind() != VnodeKind::Dir) {
    return kerr(KError::Inval);
  }
  if (!Landlock::allows(parent, Landlock::MakeSock)) return kerr(KError::Acces);
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = Vnode::create(VnodeKind::Sock, name, nullptr, 0);
  if (!vn) {
    return kerr(KError::Nomem);
  }
  if (is_conn()) {
    auto listen = UnixListen::create(kind_ == Kind::Seqpacket);
    if (!listen) {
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
  } else {
    vn->set_unix_dgram(this);
    if (auto st = parent->add_child(name, vn); !st) {
      vn->set_unix_dgram(nullptr);
      return st;
    }
    bind_vn_ = vn;
  }
  local_ = addr;
  state_ = State::Bound;
  return kok();
}

KStatus UnixSock::bind_abstract(const UnixAddr& addr) {
  if (is_conn()) {
    auto listen = UnixListen::create(kind_ == Kind::Seqpacket);
    if (!listen) {
      return kerr(KError::Nomem);
    }
    if (auto st = abs_bind_listen(addr, listen.get()); !st) {
      return st;
    }
    listen->attach_abstract(addr);
    listen_ = std::move(listen);
  } else {
    if (auto st = abs_bind_dgram(addr, this); !st) {
      return st;
    }
  }
  local_ = addr;
  state_ = State::Bound;
  return kok();
}

KStatus UnixSock::bind(const UnixAddr& addr) {
  if (state_ != State::Unbound || addr.len == 0) {
    return kerr(KError::Inval);
  }
  if (addr.len >= DAVEOS_UNIX_PATH_MAX) {
    return kerr(KError::Inval);
  }
  return addr.abstract ? bind_abstract(addr) : bind_pathname(addr);
}

KStatus UnixSock::listen(int backlog) {
  if (!is_conn()) {
    return kerr(KError::Inval);
  }
  if ((state_ != State::Bound && state_ != State::Listening) || !listen_) {
    return kerr(KError::Inval);
  }
  if (auto st = listen_->start(backlog); !st) {
    return st;
  }
  IrqSave irq;
  state_ = State::Listening;
  poll_wake_list(unconnected_pollers_.take_all());
  return kok();
}

KStatus UnixSock::connect(const UnixAddr& addr) {
  if (addr.len == 0) {
    return kerr(KError::Inval);
  }
  if (is_conn()) {
    if (state_ != State::Unbound) {
      return kerr(KError::Inval);
    }
    KRefPtr<UnixListen> listen;
    if (addr.abstract) {
      listen = abs_find_listen(addr);
    } else {
      Vnode* cwd =
          Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
      auto vn = vfs.lookup(addr.view(), cwd);
      if (!vn || vn->kind() != VnodeKind::Sock) {
        return kerr(KError::NotFound);
      }
      listen = KRefPtr<UnixListen>::share(vn->unix_listen());
    }
    if (!listen) {
      return kerr(KError::NotFound);
    }
    return listen->connect(*this, addr);
  }

  /* Datagram: remember peer for default send destination. */
  if (state_ == State::Listening) {
    return kerr(KError::Inval);
  }
  UnixSock* peer = resolve_dgram(addr);
  if (peer == nullptr) {
    return kerr(KError::NotFound);
  }
  peer_addr_ = addr;
  has_peer_addr_ = true;
  if (peer_dgram_ != nullptr) {
    if (peer_dgram_->peer_dgram_ == this) {
      peer_dgram_->peer_dgram_ = nullptr;
    }
    peer_dgram_ = nullptr;
  }
  peer_cred_ = {0, UINT32_MAX, UINT32_MAX};
  if (state_ == State::Unbound) {
    state_ = State::Connected;
  }
  return kok();
}

UnixSock* UnixSock::resolve_dgram(const UnixAddr& addr) const {
  if (addr.abstract) {
    return abs_find_dgram(addr);
  }
  Vnode* cwd =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  auto vn = vfs.lookup(addr.view(), cwd);
  if (!vn || vn->kind() != VnodeKind::Sock) {
    return nullptr;
  }
  return vn->unix_dgram();
}

KResult<int64_t> UnixSock::dgram_enqueue(const uint8_t* data, size_t len,
                                         const UnixAddr& from, File* scm) {
  if (len > DAVEOS_UNIX_DGRAM_MAX) {
    if (scm != nullptr) {
      scm->put();
    }
    return kerr_t<int64_t>(KError::Inval);
  }
  Thread* waiter = nullptr;
  {
    MutexGuard g(dgram_lock_);
    if (inbox_bytes_ + len > DAVEOS_UNIX_DGRAM_BUDGET) {
      if (scm != nullptr) {
        scm->put();
      }
      return kerr_t<int64_t>(KError::Again);
    }
    DgramMsg msg{};
    if (len > 0) {
      msg.data.reset(new (std::nothrow) uint8_t[len]);
      if (!msg.data) {
        if (scm != nullptr) {
          scm->put();
        }
        return kerr_t<int64_t>(KError::Nomem);
      }
      memcpy(msg.data.get(), data, len);
    }
    msg.len = len;
    msg.from = from;
    msg.scm = scm;
    size_t const before = inbox_.size();
    inbox_.push_back(std::move(msg));
    if (inbox_.size() != before + 1) {
      if (scm != nullptr) {
        scm->put();
      }
      return kerr_t<int64_t>(KError::Nomem);
    }
    inbox_bytes_ += len;
    waiter = dgram_wait_;
    dgram_wait_ = nullptr;
    dgram_proc_ = nullptr;
    dgram_pollers_.wake_all();
  }
  if (waiter != nullptr) {
    set_result(waiter, 0);
    wake_one(waiter);
  }
  return static_cast<int64_t>(len);
}

void UnixSock::dgram_wake() {
  MutexGuard g(dgram_lock_);
  dgram_pollers_.wake_all();
}

bool UnixSock::cancel_dgram_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<UnixSock*>(ctx);
  MutexGuard g(self->dgram_lock_);
  if (self->dgram_wait_ != t) {
    return false;
  }
  self->dgram_wait_ = nullptr;
  self->dgram_proc_ = nullptr;
  return true;
}

KResult<int64_t> UnixSock::read(uintptr_t user_buf, size_t len) {
  if (shut_rd_ || !in_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_ == Kind::Stream && state_ != State::Connected) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_ == Kind::Seqpacket && state_ != State::Connected) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return in_->read(user_buf, len);
}

KResult<int64_t> UnixSock::write(uintptr_t user_buf, size_t len) {
  if (shut_wr_ || !out_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_ != Kind::Dgram && state_ != State::Connected) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return out_->write(user_buf, len);
}

KResult<int64_t> UnixSock::sendto_kbuf(const uint8_t* data, size_t len,
                                       const UnixAddr* dest) {
  if (!is_packet() || shut_wr_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  int rights_fd = -1;
  int rights_sender = 0;
  {
    MutexGuard g(dgram_lock_);
    rights_fd = pending_fd_;
    rights_sender = pending_sender_;
    pending_fd_ = -1;
    pending_sender_ = 0;
    if (pending_scm_ != nullptr) {
      pending_scm_->put();
      pending_scm_ = nullptr;
    }
  }

  Pipe* dest_pipe = nullptr;
  if (kind_ == Kind::Seqpacket) {
    if (state_ != State::Connected || !out_) {
      return kerr_t<int64_t>(KError::Inval);
    }
    dest_pipe = out_.get();
  } else {
    UnixSock* target = nullptr;
    if (dest != nullptr && dest->len != 0) {
      target = resolve_dgram(*dest);
    } else if (peer_dgram_ != nullptr) {
      target = peer_dgram_;
    } else if (has_peer_addr_) {
      target = resolve_dgram(peer_addr_);
    }
    if (target == nullptr || !target->in_) {
      return kerr_t<int64_t>(KError::Inval);
    }
    dest_pipe = target->in_.get();
  }
  if (len > DAVEOS_UNIX_DGRAM_MAX && kind_ == Kind::Dgram) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (rights_fd >= 0) {
    if (auto st = dest_pipe->publish_rights(rights_sender, &rights_fd, 1);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  return dest_pipe->write_kbuf(data, len);
}

KResult<int64_t> UnixSock::sendto(uintptr_t user_buf, size_t len,
                                  const UnixAddr* dest) {
  if (len > DAVEOS_UNIX_DGRAM_MAX) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint8_t stack[4096];
  std::unique_ptr<uint8_t[]> heap;
  uint8_t* buf = stack;
  if (len > sizeof(stack)) {
    heap.reset(new (std::nothrow) uint8_t[len]);
    if (!heap) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    buf = heap.get();
  }
  if (len > 0 && !UAccess::copyin(buf, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return sendto_kbuf(buf, len, dest);
}

KResult<int64_t> UnixSock::recvfrom(uintptr_t user_buf, size_t len,
                                    UnixAddr* src_out) {
  if (!is_packet() || !in_ || shut_rd_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_ == Kind::Seqpacket && state_ != State::Connected) {
    return kerr_t<int64_t>(KError::Inval);
  }
  /* One channel message. Rights ride in that channel and are queued for
   * recv_file while the datagram bytes are copied out. */
  auto n = in_->read(user_buf, len);
  if (src_out != nullptr && n) {
    *src_out = UnixAddr{};
  }
  return n;
}

KStatus UnixSock::send_rights(int fd) {
  if (Process::current == nullptr || fd < 0) {
    return kerr(KError::Inval);
  }
  if (Process::current->fds.file(fd) == nullptr || shut_wr_) {
    return kerr(KError::Inval);
  }
  int sender = static_cast<int>(Process::current->id);
  /* Unconnected datagram: the destination is chosen by the following send. */
  if (kind_ == Kind::Dgram && (state_ != State::Connected || !out_)) {
    MutexGuard g(dgram_lock_);
    if (pending_fd_ >= 0) {
      return kerr(KError::Again);
    }
    pending_sender_ = sender;
    pending_fd_ = fd;
    return kok();
  }
  if (!out_) {
    return kerr(KError::Inval);
  }
  if (!out_->carries_rights()) {
    File* payload = Process::current->fds.file(fd);
    return out_->send_file(*payload);
  }
  return out_->publish_rights(sender, &fd, 1);
}

KResult<File*> UnixSock::recv_file() {
  if (!in_ || shut_rd_) {
    return kerr_t<File*>(KError::Inval);
  }
  return in_->take_rights();
}

KStatus UnixSock::shutdown(int how) {
  if (kind_ == Kind::Seqpacket && state_ != State::Connected) {
    return kerr(KError::Inval);
  }
  if (kind_ == Kind::Stream && state_ != State::Connected) {
    return kerr(KError::Inval);
  }
  if (how == DAVEOS_SHUT_RD || how == DAVEOS_SHUT_RDWR) {
    shut_rd_ = true;
    if (in_ && in_reader_) {
      in_->detach_reader();
      in_reader_ = false;
    }
    /* Drop the dgram placeholder writer so a blocked read wakes. */
    if (kind_ == Kind::Dgram && in_ && in_writer_) {
      in_->detach_writer();
      in_writer_ = false;
    }
  }
  if (how == DAVEOS_SHUT_WR || how == DAVEOS_SHUT_RDWR) {
    shut_wr_ = true;
    if (out_ && out_writer_) {
      out_->detach_writer();
      out_writer_ = false;
    }
  }
  return kok();
}

uint16_t UnixSock::poll(uint16_t events) const {
  if (state_ == State::Listening && listen_) {
    return listen_->poll(events);
  }
  if (!in_ && !out_) {
    return 0;
  }
  uint16_t rev = 0;
  if (in_ && !shut_rd_) {
    rev |= in_->poll(false, events);
  } else if ((events & DAVEOS_POLLIN) != 0) {
    rev |= DAVEOS_POLLIN | DAVEOS_POLLHUP;
  }
  if (out_ && !shut_wr_) {
    // A pipe reports POLLERR when its last reader goes away. For a
    // connected Unix socket this is an orderly peer shutdown, not a
    // pending SO_ERROR. The receive half supplies EOF and POLLHUP.
    uint16_t writable = out_->poll(true, events);
    if (is_conn()) writable &= ~DAVEOS_POLLERR;
    rev |= writable;
  } else if (kind_ == Kind::Dgram && !out_ && !shut_wr_ &&
             (events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  } else if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT | DAVEOS_POLLERR;
  }
  return rev;
}

void UnixSock::poll_subscribe(PollWaiter& w) {
  {
    IrqSave irq;
    if (state_ != State::Listening && !in_ && !out_) {
      unconnected_pollers_.add(&w);
      return;
    }
  }
  if (state_ == State::Listening && listen_) {
    listen_->poll_subscribe(w);
    return;
  }
  if (in_) {
    in_->poll_subscribe(w);
  }
  if (out_) {
    out_->poll_subscribe(w, /*socket_out=*/true);
  }
}

void UnixSock::poll_unsubscribe(PollWaiter& w) {
  {
    IrqSave irq;
    if (state_ != State::Listening && !in_ && !out_) {
      unconnected_pollers_.remove(&w);
      return;
    }
  }
  if (state_ == State::Listening && listen_) {
    listen_->poll_unsubscribe(w);
    return;
  }
  if (in_) {
    in_->poll_unsubscribe(w);
  }
  if (out_) {
    out_->poll_unsubscribe(w, /*socket_out=*/true);
  }
}

KRefPtr<UnixListen> UnixListen::create(bool seqpacket) {
  auto* l = new (std::nothrow) UnixListen(seqpacket);
  if (l == nullptr) {
    return {};
  }
  l->ref_ = 1;
  l->id_ = next_listener_id.fetch_add(1, std::memory_order_relaxed);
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

void UnixListen::attach_abstract(UnixAddr addr) {
  abs_ = addr;
  has_abs_ = true;
}

void UnixListen::clear_abstract() {
  if (has_abs_) {
    UnixSock::abs_unbind_listen(this);
    has_abs_ = false;
    abs_ = UnixAddr{};
  }
}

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
  listener_cred_ = current_cred();
  listening_ = true;
  return kok();
}

void UnixListen::shutdown() {
  /* Dropping queued endpoints can wake peers and release SCM_RIGHTS files.
   * Run their destructors outside the listener lock. */
  std::vector<std::unique_ptr<UnixSock>> dropped;
  {
    MutexGuard g(lock_);
    if (closed_) {
      return;
    }
    closed_ = true;
    listening_ = false;
    dropped = std::move(pending_);
    set_result(accept_wait_, -DAVEOS_EINVAL);
    wake_one(accept_wait_);
    accept_wait_ = nullptr;
    if (vnode_) {
      vnode_->set_unix_listen(nullptr);
      vnode_.reset();
    }
    if (has_abs_) {
      UnixSock::abs_unbind_listen(this);
      has_abs_ = false;
      abs_ = UnixAddr{};
    }
    pollers_.wake_all();
  }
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

void UnixListen::poll_subscribe(PollWaiter& w) {
  MutexGuard g(lock_);
  pollers_.add(&w);
}

void UnixListen::poll_unsubscribe(PollWaiter& w) {
  MutexGuard g(lock_);
  pollers_.remove(&w);
}

bool UnixListen::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<UnixListen*>(ctx);
  MutexGuard g(self->lock_);
  if (self->accept_wait_ != t) {
    return false;
  }
  self->accept_wait_ = nullptr;
  return true;
}

KResult<std::unique_ptr<UnixSock>> UnixListen::accept() {
  MutexGuard g(lock_);
  if (closed_ || !listening_) {
    return kerr_t<std::unique_ptr<UnixSock>>(KError::Inval);
  }
  if (!pending_.empty()) {
    auto server = std::move(pending_.front());
    pending_.erase(pending_.begin());
    return server;
  }
  if (accept_wait_ || io_nonblock_now() || scheduler.current == nullptr) {
    return kerr_t<std::unique_ptr<UnixSock>>(KError::Again);
  }
  accept_wait_ = scheduler.current;
  thread_arm_io_cancel(*scheduler.current, &UnixListen::cancel_wait_io, this);
  scheduler.current->state = THREAD_WAITING;
  thread_apply_sock_timeout();
  return kerr_t<std::unique_ptr<UnixSock>>(KError::IoBlock);
}

KStatus UnixListen::connect(UnixSock& client, const UnixAddr& addr) {
  if ((client.kind() == UnixSock::Kind::Seqpacket) != seqpacket_) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (closed_ || !listening_) {
    return kerr(KError::ConnRefused);
  }
  if (pending_.size() >= static_cast<size_t>(backlog_)) {
    return kerr(KError::Again);
  }
  auto server = UnixSock::create(client.kind());
  KRefPtr<Pipe> a2b = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                         /*packet=*/seqpacket_);
  KRefPtr<Pipe> b2a = Pipe::create_socket(PIPE_CAP_DEFAULT, /*reliable=*/true,
                                         /*packet=*/seqpacket_);
  if (!server || !a2b || !b2a) {
    return kerr(KError::Nomem);
  }
  if (client.state() != UnixSock::State::Unbound) {
    return kerr(KError::Inval);
  }
  /* Only connect the client once the server endpoint has a queue slot.
   * Both directions then work even if the client closes before accept. */
  size_t const before = pending_.size();
  pending_.push_back(std::move(server));
  if (pending_.size() != before + 1) {
    return kerr(KError::Nomem);
  }
  pending_.back()->local_ = addr;
  pending_.back()->become_connected(b2a, a2b, current_cred());
  client.peer_addr_ = addr;
  client.become_connected(a2b, b2a, listener_cred_);
  {
    IrqSave irq;
    /* An expired timer owns completion until the acceptor detaches. */
    if (accept_wait_ != nullptr && !accept_wait_->has_block_result) {
      set_result(accept_wait_, 0);
      wake_one(accept_wait_);
      accept_wait_ = nullptr;
    }
  }
  pollers_.wake_all();
  return kok();
}
