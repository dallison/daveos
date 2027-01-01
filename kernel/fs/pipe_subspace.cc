#include "pipe.h"

#include "daveos_syscalls.h"
#include "eventfd.h"
#include "irqsave.h"
#include "memacct.h"
#include "process.h"
#include "sched.h"
#include "subspace/server.h"
#include "subspace/shm_file.h"
#include "thread.h"
#include "uaccess.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace pipe_geom {
namespace {
std::atomic<int> g_slots{kDefaultSlots};
std::atomic<int64_t> g_slot_size{kDefaultSlotSize};
}  // namespace

int slots() { return g_slots.load(std::memory_order_relaxed); }

int64_t slot_size() { return g_slot_size.load(std::memory_order_relaxed); }

KStatus set_slots(int n) {
  if (n < kMinSlots || n > kMaxSlots) {
    return kerr(KError::Inval);
  }
  g_slots.store(n, std::memory_order_relaxed);
  return kok();
}

KStatus set_slot_size(int64_t n) {
  n = subspace::AlignedSlotSize(n);
  if (n < kMinSlotSize || n > kMaxSlotSize) {
    return kerr(KError::Inval);
  }
  g_slot_size.store(n, std::memory_order_relaxed);
  return kok();
}
}  // namespace pipe_geom

/* Distinguishes an SCM_RIGHTS marker from payload bytes. The words after
 * it are the subspace write_fds layout: sender id, count, fd numbers.
 * The files themselves are queued on the pipe at send. */
constexpr int kPipeRightsMagic = 0x524D4353;

namespace {

std::atomic<uint64_t> pipe_channel_seq{1};

size_t round_pipe_size(uint64_t arg, bool* too_big) {
  constexpr size_t page = 4096;
  *too_big = false;
  if (arg < page) {
    arg = page;
  }
  size_t pages = static_cast<size_t>((arg + page - 1) / page);
  size_t pow2 = 1;
  while (pow2 < pages) {
    if (pow2 > (SIZE_MAX / 2)) {
      *too_big = true;
      return 0;
    }
    pow2 *= 2;
  }
  if (pow2 > PIPE_CAP_MAX / page) {
    *too_big = true;
    return 0;
  }
  return pow2 * page;
}

uintptr_t slot_user(subspace::Channel* ch, Process* proc, int buf_index,
                    int slot_id) {
  if (ch == nullptr || proc == nullptr || buf_index < 0 || slot_id < 0 ||
      buf_index >= static_cast<int>(ch->buffers.size())) {
    return 0;
  }
  auto* file_vn = ch->buffers[static_cast<size_t>(buf_index)].vnode.get();
  uintptr_t base = proc->shared_vnode_base(file_vn);
  if (base == 0) {
    return 0;
  }
  int64_t slot_size = ch->buffer_slot_sizes[static_cast<size_t>(buf_index)];
  size_t off = subspace::SlotStride(slot_size) * static_cast<size_t>(slot_id) +
               subspace::kMessagePrefixSize;
  return base + off;
}

}  // namespace

/* Extra read fd. The original pipe() read end stays on PipeChannel::sub. */
struct PipeReader {
  subspace::Subscriber sub;
  subspace::Subscriber::Message held{};
  size_t held_off = 0;
  bool held_valid = false;
  size_t unread = 0;
  bool live = false;
  Thread* wait = nullptr;
  Process* proc = nullptr;
  uintptr_t buf = 0;
  size_t len = 0;
  /* buf is a pipe_msg struct, not a byte buffer. */
  bool msg = false;
};

struct PipeChannel {
  std::string name;
  subspace::Publisher pub;
  subspace::Subscriber sub;
  int num_slots = 0;
  int inflight = 0;
  Thread* lease_owner = nullptr;
  /* Byte streams pack many write() calls into one unpublished slot. */
  void* stream_payload = nullptr;
  size_t stream_cap = 0;
  size_t stream_fill = 0;
  subspace::Subscriber::Message held{};
  size_t held_off = 0;
  bool held_valid = false;
  std::vector<PipeReader> extras;
  /* Kernel-only metadata: never trust credentials in the mapped payload.
   * A slot cannot be reused until its message has been released. */
  std::unique_ptr<Thread::SocketSender[]> senders;

  static Thread::SocketSender sender(Process* p) {
    return SocketCredentials::capture(p, false);
  }

  void record_sender(Process* p) {
    const int slot = pub.pending_slot();
    if (senders && slot >= 0 && slot < num_slots) {
      senders[slot] = sender(p);
    }
  }
};

namespace {

bool slots_free(const PipeChannel& ch) {
  /* inflight can drift from the CCB after activation and partial flushes.
   * ClaimSlotReliable uses the free/retired bits, so waiters must too. */
  return ch.pub.slot_ready();
}

KStatus copy_held_out(PipeChannel& ch, uintptr_t user, size_t n, Process* proc) {
  if (n == 0) {
    return kok();
  }
  if (ch.held.buffer != nullptr) {
    const auto* bytes =
        static_cast<const uint8_t*>(ch.held.buffer) + ch.held_off;
    KStatus st = proc != nullptr ? UAccess::copyout_process(proc, user, bytes, n)
                                 : UAccess::copyout(user, bytes, n);
    return st ? kok() : kerr(KError::Fault);
  }
  subspace::Channel* sc = ch.sub.channel();
  if (sc == nullptr || ch.held.buffer_index < 0 || ch.held.slot_id < 0 ||
      ch.held.buffer_index >= static_cast<int>(sc->buffers.size())) {
    return kerr(KError::Fault);
  }
  auto* vn = sc->buffers[static_cast<size_t>(ch.held.buffer_index)].vnode.get();
  int64_t slot_size =
      sc->buffer_slot_sizes[static_cast<size_t>(ch.held.buffer_index)];
  size_t off = subspace::SlotStride(slot_size) *
                   static_cast<size_t>(ch.held.slot_id) +
               subspace::kMessagePrefixSize + ch.held_off;
  uint8_t tmp[256];
  size_t done = 0;
  while (done < n) {
    size_t chunk = sizeof(tmp);
    if (chunk > n - done) {
      chunk = n - done;
    }
    if (!subspace::shm_kread(vn, off + done, tmp, chunk)) {
      return kerr(KError::Fault);
    }
    KStatus st = proc != nullptr
                     ? UAccess::copyout_process(proc, user + done, tmp, chunk)
                     : UAccess::copyout(user + done, tmp, chunk);
    if (!st) {
      return kerr(KError::Fault);
    }
    done += chunk;
  }
  return kok();
}

KStatus copy_reader_out(PipeReader& r, uintptr_t user, size_t n, Process* proc) {
  if (n == 0) {
    return kok();
  }
  if (r.held.buffer != nullptr) {
    const auto* bytes = static_cast<const uint8_t*>(r.held.buffer) + r.held_off;
    KStatus st = proc != nullptr ? UAccess::copyout_process(proc, user, bytes, n)
                                 : UAccess::copyout(user, bytes, n);
    return st ? kok() : kerr(KError::Fault);
  }
  subspace::Channel* sc = r.sub.channel();
  if (sc == nullptr || r.held.buffer_index < 0 || r.held.slot_id < 0 ||
      r.held.buffer_index >= static_cast<int>(sc->buffers.size())) {
    return kerr(KError::Fault);
  }
  auto* vn = sc->buffers[static_cast<size_t>(r.held.buffer_index)].vnode.get();
  int64_t slot_size =
      sc->buffer_slot_sizes[static_cast<size_t>(r.held.buffer_index)];
  size_t off = subspace::SlotStride(slot_size) *
                   static_cast<size_t>(r.held.slot_id) +
               subspace::kMessagePrefixSize + r.held_off;
  uint8_t tmp[256];
  size_t done = 0;
  while (done < n) {
    size_t chunk = sizeof(tmp);
    if (chunk > n - done) {
      chunk = n - done;
    }
    if (!subspace::shm_kread(vn, off + done, tmp, chunk)) {
      return kerr(KError::Fault);
    }
    KStatus st = proc != nullptr
                     ? UAccess::copyout_process(proc, user + done, tmp, chunk)
                     : UAccess::copyout(user + done, tmp, chunk);
    if (!st) {
      return kerr(KError::Fault);
    }
    done += chunk;
  }
  return kok();
}

void release_reader_held(PipeReader& r) {
  if (!r.held_valid) {
    return;
  }
  (void)r.sub.release_message(r.held);
  r.held = {};
  r.held_off = 0;
  r.held_valid = false;
}

void release_held(PipeChannel& ch) {
  if (!ch.held_valid) {
    return;
  }
  (void)ch.sub.release_message(ch.held);
  ch.held = {};
  ch.held_off = 0;
  ch.held_valid = false;
  if (ch.inflight > 0) {
    ch.inflight--;
  }
}

/* Userspace pipe_msg: three 8-byte fields, data then len then ordinal. */
struct PipeMsgUser {
  uint64_t data;
  uint64_t len;
  uint64_t ordinal;
};
static_assert(sizeof(PipeMsgUser) == 24);

struct ViewOut {
  enum class Kind { Msg, Empty, Err } kind = Kind::Empty;
  KError err = KError::Ok;
  int64_t len = 0;
  /* Primary byte capacity dropped with the previous message. */
  bool freed = false;
};

void clear_fanout_wait(PipeReader& extra) {
  extra.wait = nullptr;
  extra.proc = nullptr;
  extra.buf = 0;
  extra.len = 0;
  extra.msg = false;
}

bool write_msg_user(Process* proc, uintptr_t user_msg, const PipeMsgUser& u) {
  KStatus st = proc != nullptr
                   ? UAccess::copyout_process(proc, user_msg, &u, sizeof(u))
                   : UAccess::copyout(user_msg, &u, sizeof(u));
  return static_cast<bool>(st);
}

void drop_view(PipeChannel& ch, bool primary, PipeReader* extra,
               size_t* accounted, bool* freed) {
  bool valid = primary ? ch.held_valid : extra->held_valid;
  if (!valid) {
    return;
  }
  const auto& held = primary ? ch.held : extra->held;
  size_t off = primary ? ch.held_off : extra->held_off;
  size_t left = held.length > off ? held.length - off : 0;
  if (*accounted >= left) {
    *accounted -= left;
  } else {
    *accounted = 0;
  }
  if (primary) {
    release_held(ch);
    if (freed != nullptr && left > 0) {
      *freed = true;
    }
  } else {
    release_reader_held(*extra);
  }
}

ViewOut take_view(Pipe& pipe, PipeChannel& ch, bool primary, PipeReader* extra,
                  size_t* accounted, Process* proc, uintptr_t user_msg) {
  ViewOut out;
  drop_view(ch, primary, extra, accounted, &out.freed);
  Process* who = proc != nullptr ? proc : Process::current;
  subspace::Subscriber& sub = primary ? ch.sub : extra->sub;
  for (;;) {
    auto msg = sub.read_message(/*wait=*/false);
    if (!msg) {
      if (msg.error() == KError::Again) {
        out.kind = ViewOut::Kind::Empty;
        return out;
      }
      out.kind = ViewOut::Kind::Err;
      out.err = msg.error();
      return out;
    }
    if (pipe.claim_rights_message(msg->buffer, msg->length, primary)) {
      size_t n = msg->length;
      (void)sub.release_message(*msg);
      if (*accounted >= n) {
        *accounted -= n;
      } else {
        *accounted = 0;
      }
      if (primary && ch.inflight > 0) {
        ch.inflight--;
      }
      if (primary && n > 0) {
        out.freed = true;
      }
      continue;
    }
    if (msg->length == 0) {
      (void)sub.release_message(*msg);
      if (primary && ch.inflight > 0) {
        ch.inflight--;
      }
      continue;
    }
    uintptr_t va = slot_user(ch.pub.channel(), who, msg->buffer_index,
                             msg->slot_id);
    if (va == 0) {
      size_t n = msg->length;
      if (*accounted >= n) {
        *accounted -= n;
      } else {
        *accounted = 0;
      }
      (void)sub.release_message(*msg);
      if (primary && ch.inflight > 0) {
        ch.inflight--;
      }
      if (primary && n > 0) {
        out.freed = true;
      }
      out.kind = ViewOut::Kind::Err;
      out.err = KError::Fault;
      return out;
    }
    if (primary) {
      ch.held = *msg;
      ch.held_off = 0;
      ch.held_valid = true;
    } else {
      extra->held = *msg;
      extra->held_off = 0;
      extra->held_valid = true;
    }
    PipeMsgUser u{static_cast<uint64_t>(va),
                  static_cast<uint64_t>(msg->length), msg->ordinal};
    if (!write_msg_user(proc, user_msg, u)) {
      drop_view(ch, primary, extra, accounted, &out.freed);
      out.kind = ViewOut::Kind::Err;
      out.err = KError::Fault;
      return out;
    }
    out.kind = ViewOut::Kind::Msg;
    out.len = static_cast<int64_t>(msg->length);
    return out;
  }
}

}  // namespace

Pipe::~Pipe() {
  close_channel();
  if (buf_) {
    memacct::heap_sub(memacct::HeapUse::Pipe, capacity_);
  }
  drain_fd_queue();
  if (reader_wait_ != nullptr) {
    finish_reader(-DAVEOS_EIO);
  }
  if (writer_wait_ != nullptr) {
    finish_writer(-DAVEOS_EPIPE);
  }
  if (fd_reader_wait_ != nullptr) {
    finish_fd_reader(-DAVEOS_EIO);
  }
  if (fd_writer_wait_ != nullptr) {
    finish_fd_writer(-DAVEOS_EPIPE);
  }
  PollWaiter* list = nullptr;
  {
    MutexGuard g(lock_);
    list = pollers_.take_all();
  }
  poll_wake_list(list);
}

void Pipe::close_channel() {
  if (!channel_) {
    return;
  }
  for (int i = 0; i < static_cast<int>(channel_->extras.size()); i++) {
    if (channel_->extras[static_cast<size_t>(i)].live) {
      close_fanout(i);
    }
  }
  if (!channel_) {
    return;
  }
  release_held(*channel_);
  channel_->pub.cancel_publish();
  channel_->lease_owner = nullptr;
  channel_->stream_fill = 0;
  channel_->stream_payload = nullptr;
  channel_->stream_cap = 0;
  std::string name = channel_->name;
  int sid = channel_->sub.id();
  int pid = channel_->pub.id();
  {
    subspace::Publisher drop_pub = std::move(channel_->pub);
    subspace::Subscriber drop_sub = std::move(channel_->sub);
  }
  if (subspace::Server::instance().ready()) {
    auto& table = subspace::Server::instance().channels();
    if (sid >= 0) {
      (void)table.remove_subscriber(name, sid, socket_owned_);
    }
    if (pid >= 0) {
      (void)table.remove_publisher(name, pid, socket_owned_);
    }
  }
  channel_.reset();
}

KRefPtr<Pipe> Pipe::create_subspace(size_t capacity, bool reliable, bool socket) {
  if (!subspace::Server::instance().ready()) {
    return {};
  }
  char name[64];
  auto& table = subspace::Server::instance().channels();
  const int slots = pipe_geom::slots();
  const int64_t slot_size = pipe_geom::slot_size();
  auto next_publisher = [&]() {
    uint64_t seq = pipe_channel_seq.fetch_add(1, std::memory_order_relaxed);
    std::snprintf(name, sizeof(name), "/pipe/%llu",
                  static_cast<unsigned long long>(seq));
    return table.create_publisher(name, slots, slot_size, reliable, socket);
  };
  auto pub = next_publisher();
  while (!pub && pub.error() == KError::Exist) {
    pub = next_publisher();
  }
  if (!pub) {
    return {};
  }
  auto sub = table.create_subscriber(name, reliable, socket);
  if (!sub) {
    int pid = pub->id();
    {
      subspace::Publisher drop = std::move(*pub);
    }
    (void)table.remove_publisher(name, pid, socket);
    return {};
  }
  int pid = pub->id();
  int sid = sub->id();
  Pipe* pipe = new (std::nothrow) Pipe();
  auto owned = std::unique_ptr<PipeChannel>(new (std::nothrow) PipeChannel());
  if (pipe == nullptr || !owned) {
    {
      subspace::Publisher drop_pub = std::move(*pub);
      subspace::Subscriber drop_sub = std::move(*sub);
    }
    (void)table.remove_subscriber(name, sid, socket);
    (void)table.remove_publisher(name, pid, socket);
    delete pipe;
    return {};
  }
  owned->name = name;
  owned->pub = std::move(*pub);
  owned->sub = std::move(*sub);
  owned->num_slots = slots;
  pipe->capacity_ = capacity;
  pipe->ref_ = 1;
  pipe->socket_owned_ = socket;
  pipe->channel_ = std::move(owned);
  /* Only explicit zero-copy requests need a mapping for a socket. */
  if (!socket && Process::current != nullptr) {
    (void)pipe->map_channel(Process::current);
  }
  return KRefPtr<Pipe>::adopt(pipe);
}

bool Pipe::copy_channel_name(char* dst, size_t cap) const {
  if (dst == nullptr || cap == 0 || !channel_) {
    return false;
  }
  MutexGuard g(lock_);
  if (!channel_) {
    return false;
  }
  size_t n = channel_->name.size();
  if (n + 1 > cap) {
    return false;
  }
  std::memcpy(dst, channel_->name.c_str(), n + 1);
  return true;
}

bool Pipe::copy_geometry(int* num_slots, int64_t* slot_size) const {
  if (num_slots == nullptr || slot_size == nullptr) {
    return false;
  }
  MutexGuard g(lock_);
  if (!channel_ || !channel_->pub.channel()) {
    return false;
  }
  subspace::Channel* sc = channel_->pub.channel();
  *num_slots = sc->num_slots;
  *slot_size = sc->slot_size;
  return true;
}

KStatus Pipe::reshape(int num_slots, int64_t slot_size) {
  if (num_slots < pipe_geom::kMinSlots || num_slots > pipe_geom::kMaxSlots) {
    return kerr(KError::Inval);
  }
  slot_size = subspace::AlignedSlotSize(slot_size);
  if (slot_size < pipe_geom::kMinSlotSize ||
      slot_size > pipe_geom::kMaxSlotSize) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (!channel_ || !channel_->pub.valid()) {
    return kerr(KError::Notsup);
  }
  if (reader_wait_ != nullptr || writer_wait_ != nullptr ||
      fd_reader_wait_ != nullptr || fd_writer_wait_ != nullptr ||
      channel_->lease_owner != nullptr) {
    return kerr(KError::Again);
  }
  for (const PipeReader& extra : channel_->extras) {
    if (extra.wait != nullptr) {
      return kerr(KError::Again);
    }
  }
  subspace::Channel* sc = channel_->pub.channel();
  if (sc != nullptr && sc->num_slots == num_slots && sc->slot_size == slot_size) {
    channel_->num_slots = num_slots;
    return kok();
  }
  if (channel_->senders && num_slots > channel_->num_slots) {
    auto senders = std::unique_ptr<Thread::SocketSender[]>(
        new (std::nothrow) Thread::SocketSender[num_slots]{});
    if (!senders) {
      return kerr(KError::Nomem);
    }
    channel_->senders = std::move(senders);
  }
  release_held(*channel_);
  for (PipeReader& extra : channel_->extras) {
    if (extra.live) {
      release_reader_held(extra);
      extra.unread = 0;
    }
  }
  channel_->pub.cancel_publish();
  channel_->lease_owner = nullptr;
  channel_->stream_fill = 0;
  channel_->stream_payload = nullptr;
  channel_->stream_cap = 0;
  channel_->inflight = 0;
  wake_slot_waiters();

  const std::string name = channel_->name;
  const bool reliable = channel_->pub.reliable();
  const int pid = channel_->pub.id();
  {
    subspace::Publisher drop = std::move(channel_->pub);
  }
  if (!subspace::Server::instance().ready()) {
    return kerr(KError::Notsup);
  }
  auto& table = subspace::Server::instance().channels();
  if (pid >= 0) {
    (void)table.remove_publisher(name, pid, socket_owned_);
  }
  if (auto st = table.replace_geometry(name, num_slots, slot_size, socket_owned_);
      !st) {
    auto again = table.create_publisher(name, num_slots, slot_size, reliable,
                                        socket_owned_);
    if (again) {
      channel_->pub = std::move(*again);
      if (channel_->pub.channel() != nullptr) {
        channel_->num_slots = channel_->pub.channel()->num_slots;
      }
    }
    return st;
  }
  auto pub = table.create_publisher(name, num_slots, slot_size, reliable,
                                    socket_owned_);
  if (!pub) {
    return kerr(pub.error());
  }
  channel_->pub = std::move(*pub);
  channel_->num_slots = num_slots;
  wake_slot_waiters();
  return kok();
}

KRefPtr<Pipe> Pipe::create_user(size_t capacity) {
  if (subspace::Server::instance().ready()) {
    if (auto pipe = create_subspace(capacity, /*reliable=*/true)) {
      return pipe;
    }
  }
  return create(capacity);
}

KRefPtr<Pipe> Pipe::create_socket(size_t capacity, bool reliable, bool packet) {
  auto pipe = create_subspace(capacity, reliable, /*socket=*/true);
  if (!pipe) {
    if (packet || !reliable) {
      return {};
    }
    auto ring = create(capacity);
    if (ring) {
      ring->socket_owned_ = true;
    }
    return ring;
  }
  pipe->channel_->senders.reset(
      new (std::nothrow) Thread::SocketSender[pipe->channel_->num_slots]{});
  if (!pipe->channel_->senders) {
    return {};
  }
  pipe->packet_ = packet;
  return pipe;
}

bool Pipe::claim_rights_message(const void* payload, size_t len, bool install) {
  (void)install;
  if (!socket_owned_ || payload == nullptr || len < 4 * sizeof(int) ||
      (len % sizeof(int)) != 0) {
    return false;
  }
  int hdr[3];
  std::memcpy(hdr, payload, sizeof(hdr));
  if (hdr[0] != kPipeRightsMagic) {
    return false;
  }
  int count = hdr[2];
  if (count < 1 || static_cast<size_t>(count) > PIPE_FD_QUEUE ||
      len != sizeof(int) * static_cast<size_t>(3 + count)) {
    return false;
  }
  return true;
}

void Pipe::pull_rights_locked() {
  if (!channel_ || !socket_owned_ || channel_->held_valid) {
    return;
  }
  for (;;) {
    auto msg = channel_->sub.read_message(/*wait=*/false);
    if (!msg) {
      return;
    }
    if (claim_rights_message(msg->buffer, msg->length, /*install=*/true)) {
      size_t n = msg->length;
      (void)channel_->sub.release_message(*msg);
      if (channel_->inflight > 0) {
        channel_->inflight--;
      }
      if (used_ >= n) {
        used_ -= n;
      } else {
        used_ = 0;
      }
      continue;
    }
    if (msg->length == 0) {
      (void)channel_->sub.release_message(*msg);
      if (channel_->inflight > 0) {
        channel_->inflight--;
      }
      continue;
    }
    channel_->held = *msg;
    channel_->held_off = 0;
    channel_->held_valid = true;
    return;
  }
}

KResult<File*> Pipe::take_rights() {
  if (!channel_) {
    return kerr_t<File*>(KError::Notsup);
  }
  OwnedFile f;
  {
    MutexGuard g(lock_);
    pull_rights_locked();
    if (fd_used_ == 0) {
      return kerr_t<File*>(KError::NotFound);
    }
    f = std::move(fd_q_[fd_head_]);
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  try_complete_writer();
  wake_pollers();
  return f.release();
}

KStatus Pipe::publish_rights(int sender, const int* fds, int count) {
  if (!channel_ || !socket_owned_ || sender <= 0 || fds == nullptr ||
      count < 1 || static_cast<size_t>(count) > PIPE_FD_QUEUE) {
    return kerr(KError::Inval);
  }
  Process* proc = Process::find(static_cast<uint32_t>(sender));
  if (proc == nullptr) {
    return kerr(KError::Inval);
  }
  /* Take counted references before waiting on lock_: a sibling thread in
   * the sending process may close these descriptors while we sleep. */
  KRefPtr<File> held[PIPE_FD_QUEUE];
  for (int i = 0; i < count; i++) {
    held[i] = proc->fds.file_ref(fds[i]);
    if (held[i].get() == nullptr) {
      return kerr(KError::Inval);
    }
  }

  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      return kerr(KError::Inval);
    }
    if (fd_used_ + static_cast<size_t>(count) > PIPE_FD_QUEUE) {
      return kerr(KError::Again);
    }
    for (int i = 0; i < count; i++) {
      size_t tail = (fd_head_ + fd_used_) % PIPE_FD_QUEUE;
      fd_q_[tail] = OwnedFile(held[i].release());
      fd_used_++;
    }
  }

  int words[3 + PIPE_FD_QUEUE];
  words[0] = kPipeRightsMagic;
  words[1] = sender;
  words[2] = count;
  std::memcpy(words + 3, fds, static_cast<size_t>(count) * sizeof(int));
  size_t n = sizeof(int) * static_cast<size_t>(3 + count);
  for (;;) {
    KStatus st = try_write_channel(words, n);
    if (st) {
      return st;
    }
    if (st.error() != KError::Again || !channel_->pub.reliable() ||
        io_nonblock_now() || scheduler.current == nullptr) {
      MutexGuard g(lock_);
      for (int i = 0; i < count && fd_used_ > 0; i++) {
        size_t tail = (fd_head_ + fd_used_ - 1) % PIPE_FD_QUEUE;
        fd_q_[tail].reset();
        fd_used_--;
      }
      return st;
    }
    if (auto w = wait_pub_slot(); !w) {
      MutexGuard g(lock_);
      for (int i = 0; i < count && fd_used_ > 0; i++) {
        size_t tail = (fd_head_ + fd_used_ - 1) % PIPE_FD_QUEUE;
        fd_q_[tail].reset();
        fd_used_--;
      }
      return w;
    }
  }
}

KStatus Pipe::map_channel(Process* proc) {
  if (!channel_ || proc == nullptr || !channel_->pub.channel()) {
    return kerr(KError::Inval);
  }
  subspace::Channel* ch = channel_->pub.channel();
  for (const auto& buf : ch->buffers) {
    if (!buf.vnode || buf.size == 0) {
      continue;
    }
    if (auto st = proc->map_shared_vnode(buf.vnode.get(), buf.size); !st) {
      return kerr(st.error());
    }
  }
  return kok();
}

bool Pipe::lease_at(Process* proc, uintptr_t user_buf, size_t len) const {
  if (!channel_ || proc == nullptr || !channel_->pub.has_pending()) {
    return false;
  }
  uintptr_t va = slot_user(channel_->pub.channel(), proc,
                           channel_->pub.pending_buffer_index(),
                           channel_->pub.pending_slot());
  return va != 0 && user_buf == va && len <= channel_->pub.pending_capacity();
}

void Pipe::wake_slot_waiters() {
  if (!channel_) {
    return;
  }
  KRefPtr<File> ready = channel_->pub.poll_file();
  if (!ready) {
    return;
  }
  if (Device* dev = ready->device()) {
    if (EventFd* efd = dev->as_eventfd()) {
      (void)efd->try_add(1);
    }
  }
}

KStatus Pipe::wait_pub_slot() {
  if (!channel_ || scheduler.current == nullptr) {
    return kerr(KError::Inval);
  }
  KRefPtr<File> ready = channel_->pub.poll_file();
  if (!ready) {
    return kerr(KError::Inval);
  }
  for (;;) {
    if (scheduler.current->kicked != 0) {
      scheduler.current->kicked = 0;
      return kerr(KError::Intr);
    }
    if (Process::has_actionable_signal()) {
      return kerr(KError::Intr);
    }
    bool slot = false;
    bool byte_space = false;
    {
      MutexGuard g(lock_);
      if (!channel_ || nreaders_ == 0) {
        return kok();
      }
      /* A leftover POLLIN must not return while every slot is still taken.
       * That path retried under the BKL and livelocked the guest. Short
       * writes pack into one slot, so the byte capacity can fill while
       * slots remain free. Returning then livelocks a blocking publisher. */
      slot = slots_free(*channel_) || channel_->pub.has_pending();
      byte_space = used_ + channel_->stream_fill < capacity_;
      if (slot && byte_space) {
        uint16_t rev = ready->poll(DAVEOS_POLLIN);
        if ((rev & DAVEOS_POLLIN) != 0) {
          if (Device* dev = ready->device()) {
            if (EventFd* efd = dev->as_eventfd()) {
              while (efd->try_read()) {
              }
            }
          }
        }
        return kok();
      }
    }
    if (!slot) {
      uint16_t rev = ready->poll(DAVEOS_POLLIN);
      if ((rev & DAVEOS_POLLIN) != 0) {
        if (Device* dev = ready->device()) {
          if (EventFd* efd = dev->as_eventfd()) {
            while (efd->try_read()) {
            }
          }
        }
        MutexGuard g(lock_);
        if (!channel_ || nreaders_ == 0 ||
            ((slots_free(*channel_) || channel_->pub.has_pending()) &&
             used_ + channel_->stream_fill < capacity_)) {
          return kok();
        }
        /* Stale wakeup: every slot is still taken. Fall through and block. */
      }
      PollWaiter waiter{};
      waiter.thread = scheduler.current;
      ready->poll_subscribe(waiter);
      rev = ready->poll(DAVEOS_POLLIN);
      if ((rev & DAVEOS_POLLIN) == 0 && !waiter.signaled) {
        IrqSave irq;
        if (!waiter.signaled && scheduler.current->kicked == 0 &&
            !Process::has_actionable_signal()) {
          scheduler.current->state = THREAD_WAITING;
          thread_block();
        }
      }
      ready->poll_unsubscribe(waiter);
      continue;
    }
    /* Slots remain, but the pipe is at its byte capacity. Publisher POLLIN
     * is already set, so wait for a reader to free bytes. */
    PollWaiter waiter{};
    waiter.thread = scheduler.current;
    poll_subscribe(waiter);
    bool ready_now = false;
    {
      MutexGuard g(lock_);
      ready_now = !channel_ || nreaders_ == 0 ||
                  used_ + channel_->stream_fill < capacity_;
    }
    if (ready_now) {
      poll_unsubscribe(waiter);
      continue;
    }
    if (!waiter.signaled && scheduler.current->kicked == 0 &&
        !Process::has_actionable_signal()) {
      IrqSave irq;
      if (!waiter.signaled && scheduler.current->kicked == 0 &&
          !Process::has_actionable_signal()) {
        scheduler.current->state = THREAD_WAITING;
        thread_block();
      }
    }
    poll_unsubscribe(waiter);
  }
}

void Pipe::arm_reader(uintptr_t user_buf, size_t len, bool as_msg) {
  reader_wait_ = scheduler.current;
  reader_proc_ = Process::current;
  reader_buf_ = user_buf;
  reader_len_ = len;
  reader_msg_ = as_msg;
  thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                       kPipeTagReader);
  scheduler.current->state = THREAD_WAITING;
}

void Pipe::arm_writer(uintptr_t user_buf, size_t len) {
  writer_wait_ = scheduler.current;
  writer_proc_ = Process::current;
  writer_buf_ = user_buf;
  writer_len_ = len;
  thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                       kPipeTagWriter);
  scheduler.current->state = THREAD_WAITING;
}

KResult<size_t> Pipe::copy_channel_locked(uintptr_t user_buf, size_t len,
                                          Process* proc, bool* saw) {
  if (saw != nullptr) {
    *saw = false;
  }
  size_t copied = 0;
  bool one = false;
  while (copied < len && !one) {
    if (!channel_->held_valid) {
      auto msg = channel_->sub.read_message(/*wait=*/false);
      if (!msg) {
        if (msg.error() == KError::Again) {
          break;
        }
        return kerr_t<size_t>(msg.error());
      }
      if (claim_rights_message(msg->buffer, msg->length, /*install=*/true)) {
        size_t n = msg->length;
        (void)channel_->sub.release_message(*msg);
        if (channel_->inflight > 0) {
          channel_->inflight--;
        }
        if (used_ >= n) {
          used_ -= n;
        } else {
          used_ = 0;
        }
        continue;
      }
      channel_->held = *msg;
      channel_->held_off = 0;
      channel_->held_valid = true;
    }
    if (channel_->senders) {
      Thread* reader = proc ? reader_wait_ : scheduler.current.get();
      int slot = channel_->held.slot_id;
      if (slot < 0 || slot >= channel_->num_slots || reader == nullptr) {
        return kerr_t<size_t>(KError::Fault);
      }
      if (copied && reader->io_sender != channel_->senders[slot]) {
        break;
      }
      reader->io_sender = channel_->senders[slot];
    }
    size_t left = channel_->held.length - channel_->held_off;
    if (left == 0) {
      release_held(*channel_);
      if (packet_) {
        if (saw != nullptr) {
          *saw = true;
        }
        break;
      }
      continue;
    }
    size_t n = left < (len - copied) ? left : (len - copied);
    if (auto st = copy_held_out(*channel_, user_buf + copied, n, proc); !st) {
      return kerr_t<size_t>(st.error());
    }
    channel_->held_off += n;
    copied += n;
    if (used_ >= n) {
      used_ -= n;
    } else {
      used_ = 0;
    }
    if (packet_ && channel_->held_off < channel_->held.length) {
      size_t drop = channel_->held.length - channel_->held_off;
      if (used_ >= drop) {
        used_ -= drop;
      } else {
        used_ = 0;
      }
      release_held(*channel_);
    } else if (channel_->held_off >= channel_->held.length) {
      release_held(*channel_);
    }
    if (packet_) {
      one = true;
      if (saw != nullptr) {
        *saw = true;
      }
    }
  }
  return static_cast<size_t>(copied);
}

Thread* Pipe::complete_reader_channel_locked() {
  if (reader_wait_ == nullptr) {
    return nullptr;
  }
  flush_stream_locked();
  if (reader_msg_) {
    if (used_ == 0 && !channel_->held_valid && nwriters_ != 0) {
      return nullptr;
    }
    if (used_ == 0 && !channel_->held_valid) {
      if (!write_msg_user(reader_proc_, reader_buf_, PipeMsgUser{})) {
        return take_reader_locked(-DAVEOS_EFAULT);
      }
      return take_reader_locked(0);
    }
    ViewOut view = take_view(*this, *channel_, /*primary=*/true, nullptr, &used_,
                             reader_proc_, reader_buf_);
    if (view.kind == ViewOut::Kind::Empty) {
      if (nwriters_ != 0) {
        return nullptr;
      }
      if (!write_msg_user(reader_proc_, reader_buf_, PipeMsgUser{})) {
        return take_reader_locked(-DAVEOS_EFAULT);
      }
      return take_reader_locked(0);
    }
    if (view.kind == ViewOut::Kind::Err) {
      return take_reader_locked(kerror_to_errno(view.err));
    }
    return take_reader_locked(view.len);
  }
  if (used_ == 0 && !channel_->held_valid && nwriters_ != 0) {
    return nullptr;
  }
  if (used_ == 0 && !channel_->held_valid) {
    return take_reader_locked(0);
  }
  bool saw = false;
  auto got = copy_channel_locked(reader_buf_, reader_len_, reader_proc_, &saw);
  if (!got) {
    return take_reader_locked(-DAVEOS_EFAULT);
  }
  if (*got == 0 && !saw && nwriters_ != 0) {
    return nullptr;
  }
  return take_reader_locked(static_cast<int64_t>(*got));
}

Thread* Pipe::complete_writer_channel_locked(bool* kick_reader) {
  if (kick_reader != nullptr) {
    *kick_reader = false;
  }
  if (writer_wait_ == nullptr) {
    return nullptr;
  }
  if (nreaders_ == 0) {
    return take_writer_locked(-DAVEOS_EPIPE);
  }
  if (channel_->stream_fill > 0 &&
      channel_->stream_fill >= channel_->stream_cap) {
    flush_stream_locked();
  }
  if (channel_->stream_fill > 0 && channel_->lease_owner == nullptr) {
    auto appended =
        append_stream_locked(writer_proc_, writer_buf_, writer_len_);
    if (appended && *appended > 0) {
      if (kick_reader != nullptr) {
        *kick_reader = true;
      }
      return take_writer_locked(static_cast<int64_t>(*appended));
    }
    if (!appended && appended.error() == KError::Fault) {
      return take_writer_locked(-DAVEOS_EFAULT);
    }
  }
  size_t occupied = used_ + channel_->stream_fill;
  size_t space = capacity_ > occupied ? capacity_ - occupied : 0;
  if (space == 0 || (packet_ && space < writer_len_)) {
    return nullptr;
  }
  if (lease_at(writer_proc_, writer_buf_, writer_len_)) {
    if (writer_len_ > capacity_ || writer_len_ > space) {
      return nullptr;
    }
    channel_->record_sender(writer_proc_);
    auto ordinal = channel_->pub.publish_message(writer_len_);
    if (!ordinal) {
      return take_writer_locked(-DAVEOS_EFAULT);
    }
    channel_->lease_owner = nullptr;
    account_published_locked(writer_len_);
    wake_slot_waiters();
    if (kick_reader != nullptr) {
      *kick_reader = true;
    }
    return take_writer_locked(static_cast<int64_t>(writer_len_));
  }
  if (channel_->pub.has_pending() && channel_->lease_owner != nullptr &&
      channel_->lease_owner != writer_wait_) {
    return nullptr;
  }
  if (channel_->stream_fill > 0) {
    flush_stream_locked();
  }
  if (!slots_free(*channel_) && !channel_->pub.has_pending()) {
    return nullptr;
  }
  size_t n = packet_ ? writer_len_ : (writer_len_ < space ? writer_len_ : space);
  auto lease = channel_->pub.get_message_buffer(n, /*wait=*/false);
  if (!lease) {
    return lease.error() == KError::Again
               ? nullptr
               : take_writer_locked(-DAVEOS_EFAULT);
  }
  if (lease->payload == nullptr) {
    channel_->pub.cancel_publish();
    channel_->lease_owner = nullptr;
    wake_slot_waiters();
    return take_writer_locked(-DAVEOS_EFAULT);
  }
  if (!UAccess::copyin_process(writer_proc_, lease->payload, writer_buf_, n)) {
    channel_->pub.cancel_publish();
    channel_->lease_owner = nullptr;
    wake_slot_waiters();
    return take_writer_locked(-DAVEOS_EFAULT);
  }
  channel_->record_sender(writer_proc_);
  if (!packet_ && n < lease->capacity) {
    channel_->stream_payload = lease->payload;
    channel_->stream_cap = lease->capacity;
    channel_->stream_fill = n;
    if (kick_reader != nullptr) {
      *kick_reader = true;
    }
    return take_writer_locked(static_cast<int64_t>(n));
  }
  auto ordinal = channel_->pub.publish_message(n);
  if (!ordinal) {
    return take_writer_locked(-DAVEOS_EFAULT);
  }
  channel_->lease_owner = nullptr;
  account_published_locked(n);
  wake_slot_waiters();
  if (kick_reader != nullptr) {
    *kick_reader = true;
  }
  return take_writer_locked(static_cast<int64_t>(n));
}

void Pipe::account_published_locked(size_t n) {
  used_ += n;
  if (!channel_) {
    return;
  }
  channel_->inflight++;
  for (auto& extra : channel_->extras) {
    if (extra.live) {
      extra.unread += n;
    }
  }
}

void Pipe::flush_stream_locked() {
  if (!channel_ || channel_->stream_fill == 0) {
    return;
  }
  if (channel_->stream_payload == nullptr || !channel_->pub.has_pending()) {
    channel_->stream_fill = 0;
    channel_->stream_payload = nullptr;
    channel_->stream_cap = 0;
    return;
  }
  size_t n = channel_->stream_fill;
  auto ordinal = channel_->pub.publish_message(n);
  channel_->stream_fill = 0;
  channel_->stream_payload = nullptr;
  channel_->stream_cap = 0;
  if (!ordinal) {
    return;
  }
  account_published_locked(n);
  wake_slot_waiters();
}

KResult<size_t> Pipe::append_stream_locked(Process* proc, uintptr_t user_buf,
                                           size_t len) {
  if (packet_ || !channel_ || channel_->lease_owner != nullptr ||
      channel_->stream_payload == nullptr || channel_->stream_fill == 0 ||
      channel_->stream_fill >= channel_->stream_cap) {
    return kerr_t<size_t>(KError::Again);
  }
  if (channel_->senders) {
    int slot = channel_->pub.pending_slot();
    Process* writer = proc ? proc : Process::current.get();
    if (slot < 0 || slot >= channel_->num_slots ||
        channel_->senders[slot] != PipeChannel::sender(writer)) {
      return kerr_t<size_t>(KError::Again);
    }
  }
  size_t occupied = used_ + channel_->stream_fill;
  size_t space = capacity_ > occupied ? capacity_ - occupied : 0;
  size_t room = channel_->stream_cap - channel_->stream_fill;
  size_t n = len < space ? len : space;
  if (n > room) {
    n = room;
  }
  if (n == 0) {
    return kerr_t<size_t>(KError::Again);
  }
  auto* dst = static_cast<uint8_t*>(channel_->stream_payload) +
              channel_->stream_fill;
  KStatus copied = proc != nullptr
                       ? UAccess::copyin_process(proc, dst, user_buf, n)
                       : UAccess::copyin(dst, user_buf, n);
  if (!copied) {
    return kerr_t<size_t>(KError::Fault);
  }
  channel_->stream_fill += n;
  if (channel_->stream_fill >= channel_->stream_cap) {
    flush_stream_locked();
  }
  return n;
}

KResult<size_t> copy_fanout_locked(Pipe& pipe, PipeReader& r, uintptr_t user_buf,
                                   size_t len, Process* proc, bool* saw) {
  if (saw != nullptr) {
    *saw = false;
  }
  size_t copied = 0;
  bool one = false;
  while (copied < len && !one) {
    if (!r.held_valid) {
      auto msg = r.sub.read_message(/*wait=*/false);
      if (!msg) {
        if (msg.error() == KError::Again) {
          break;
        }
        return kerr_t<size_t>(msg.error());
      }
      if (pipe.claim_rights_message(msg->buffer, msg->length,
                                    /*install=*/false)) {
        size_t n = msg->length;
        (void)r.sub.release_message(*msg);
        if (r.unread >= n) {
          r.unread -= n;
        } else {
          r.unread = 0;
        }
        continue;
      }
      if (msg->length == 0) {
        (void)r.sub.release_message(*msg);
        if (pipe.packet_mode()) {
          if (saw != nullptr) {
            *saw = true;
          }
          break;
        }
        continue;
      }
      r.held = *msg;
      r.held_off = 0;
      r.held_valid = true;
    }
    size_t left = r.held.length - r.held_off;
    if (left == 0) {
      release_reader_held(r);
      continue;
    }
    size_t n = left < (len - copied) ? left : (len - copied);
    if (auto st = copy_reader_out(r, user_buf + copied, n, proc); !st) {
      return kerr_t<size_t>(st.error());
    }
    r.held_off += n;
    copied += n;
    if (r.unread >= n) {
      r.unread -= n;
    } else {
      r.unread = 0;
    }
    if (pipe.packet_mode() && r.held_off < r.held.length) {
      size_t drop = r.held.length - r.held_off;
      if (r.unread >= drop) {
        r.unread -= drop;
      } else {
        r.unread = 0;
      }
      release_reader_held(r);
    } else if (r.held_off >= r.held.length) {
      release_reader_held(r);
    }
    if (pipe.packet_mode()) {
      one = true;
      if (saw != nullptr) {
        *saw = true;
      }
    }
  }
  return static_cast<size_t>(copied);
}

bool Pipe::drop_fanout_waiter(Thread* t) {
  if (!channel_ || t == nullptr) {
    return false;
  }
  for (auto& extra : channel_->extras) {
    if (extra.wait != t) {
      continue;
    }
    clear_fanout_wait(extra);
    return true;
  }
  return false;
}

Thread* Pipe::complete_fanout_waiter_locked() {
  if (!channel_) {
    return nullptr;
  }
  bool waiting = false;
  for (const auto& extra : channel_->extras) {
    if (extra.live && extra.wait != nullptr) {
      waiting = true;
      break;
    }
  }
  if (!waiting) {
    return nullptr;
  }
  flush_stream_locked();
  for (auto& extra : channel_->extras) {
    if (!extra.live || extra.wait == nullptr) {
      continue;
    }
    bool have = extra.held_valid || extra.unread > 0;
    if (!have && nwriters_ != 0) {
      continue;
    }
    Thread* t = extra.wait;
    if (extra.msg) {
      if (!have) {
        int64_t n = 0;
        if (!write_msg_user(extra.proc, extra.buf, PipeMsgUser{})) {
          n = -DAVEOS_EFAULT;
        }
        clear_fanout_wait(extra);
        thread_complete_io(*t, n);
        return t;
      }
      ViewOut view = take_view(*this, *channel_, /*primary=*/false, &extra,
                               &extra.unread, extra.proc, extra.buf);
      if (view.kind == ViewOut::Kind::Empty && nwriters_ != 0) {
        continue;
      }
      int64_t n = 0;
      if (view.kind == ViewOut::Kind::Msg) {
        n = view.len;
      } else if (view.kind == ViewOut::Kind::Err) {
        n = kerror_to_errno(view.err);
      } else if (!write_msg_user(extra.proc, extra.buf, PipeMsgUser{})) {
        n = -DAVEOS_EFAULT;
      }
      clear_fanout_wait(extra);
      thread_complete_io(*t, n);
      return t;
    }
    if (!have) {
      clear_fanout_wait(extra);
      thread_complete_io(*t, 0);
      return t;
    }
    IrqSave irq;
    Process* saved = Process::current;
    activate_proc(extra.proc);
    bool saw = false;
    auto got = copy_fanout_locked(*this, extra, extra.buf, extra.len, extra.proc,
                                  &saw);
    restore_as(saved);
    if (got && *got == 0 && !saw && nwriters_ != 0) {
      continue;
    }
    clear_fanout_wait(extra);
    int64_t n = got ? static_cast<int64_t>(*got) : -DAVEOS_EFAULT;
    thread_complete_io(*t, n);
    return t;
  }
  return nullptr;
}

KResult<int> Pipe::add_fanout_reader() {
  if (!channel_ || !subspace::Server::instance().ready()) {
    return kerr_t<int>(KError::Notsup);
  }
  MutexGuard g(lock_);
  if (!channel_) {
    return kerr_t<int>(KError::Notsup);
  }
  /* Publish packed stream bytes first so the new reader can skip them.
   * Those writes happened before this fd existed. */
  flush_stream_locked();
  auto sub = subspace::Server::instance().channels().create_subscriber(
      channel_->name, channel_->pub.reliable(), socket_owned_);
  if (!sub) {
    return kerr_t<int>(sub.error());
  }
  if (auto st = sub->skip_existing(); !st) {
    const int sid = sub->id();
    {
      subspace::Subscriber drop = std::move(*sub);
    }
    (void)subspace::Server::instance().channels().remove_subscriber(
        channel_->name, sid, socket_owned_);
    return kerr_t<int>(st.error());
  }
  PipeReader reader;
  reader.sub = std::move(*sub);
  reader.live = true;
  channel_->extras.push_back(std::move(reader));
  return static_cast<int>(channel_->extras.size() - 1);
}

KResult<int64_t> Pipe::read_fanout(int index, uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (!socket_owned_ && Process::current != nullptr) {
    (void)map_channel(Process::current);
  }
  MutexGuard g(lock_);
  flush_stream_locked();
  if (!channel_ || index < 0 ||
      index >= static_cast<int>(channel_->extras.size())) {
    return kerr_t<int64_t>(KError::Inval);
  }
  PipeReader& extra = channel_->extras[static_cast<size_t>(index)];
  if (!extra.live) {
    return kerr_t<int64_t>(KError::Inval);
  }
  bool saw = false;
  auto got = copy_fanout_locked(*this, extra, user_buf, len, nullptr, &saw);
  if (!got) {
    return kerr_t<int64_t>(got.error());
  }
  if (*got > 0 || saw) {
    return static_cast<int64_t>(*got);
  }
  if (nwriters_ == 0) {
    return int64_t{0};
  }
  if (extra.wait != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  extra.wait = scheduler.current;
  extra.proc = Process::current;
  extra.buf = user_buf;
  extra.len = len;
  extra.msg = false;
  thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                       kPipeTagFanout);
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

KResult<int64_t> Pipe::read_msg(int index, uintptr_t user_msg) {
  if (user_msg == 0 || !channel_) {
    return kerr_t<int64_t>(!channel_ ? KError::Notsup : KError::Inval);
  }
  if (Process::current != nullptr) {
    if (auto st = map_channel(Process::current); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  bool kick_writer = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (!channel_) {
      return kerr_t<int64_t>(KError::Notsup);
    }
    bool primary = index < 0;
    PipeReader* extra = nullptr;
    size_t* accounted = &used_;
    if (!primary) {
      if (index >= static_cast<int>(channel_->extras.size())) {
        return kerr_t<int64_t>(KError::Inval);
      }
      extra = &channel_->extras[static_cast<size_t>(index)];
      if (!extra->live) {
        return kerr_t<int64_t>(KError::Inval);
      }
      accounted = &extra->unread;
    }
    if ((primary ? reader_wait_ : extra->wait) != nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    ViewOut view =
        take_view(*this, *channel_, primary, extra, accounted, nullptr, user_msg);
    if (view.freed) {
      kick_writer = true;
    }
    if (view.kind == ViewOut::Kind::Msg) {
      result = view.len;
    } else if (view.kind == ViewOut::Kind::Err) {
      result = kerr_t<int64_t>(view.err);
    } else if (nwriters_ == 0) {
      if (!write_msg_user(nullptr, user_msg, PipeMsgUser{})) {
        result = kerr_t<int64_t>(KError::Fault);
      } else {
        result = int64_t{0};
      }
    } else if (io_nonblock_now() || scheduler.current == nullptr ||
               Process::current == nullptr) {
      result = kerr_t<int64_t>(KError::Again);
    } else if (primary) {
      arm_reader(user_msg, sizeof(PipeMsgUser), /*as_msg=*/true);
      result = kerr_t<int64_t>(KError::IoBlock);
    } else {
      extra->wait = scheduler.current;
      extra->proc = Process::current;
      extra->buf = user_msg;
      extra->len = sizeof(PipeMsgUser);
      extra->msg = true;
      thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                           kPipeTagFanout);
      scheduler.current->state = THREAD_WAITING;
      result = kerr_t<int64_t>(KError::IoBlock);
    }
  }
  if (kick_writer) {
    try_complete_writer();
    wake_pollers();
  }
  return result;
}

size_t Pipe::readable() const {
  MutexGuard g(lock_);
  size_t n = used_;
  /* A short stream write stays in the open slot until the next write or a
   * reader flushes it. Those bytes are already readable. */
  if (channel_ != nullptr) {
    n += channel_->stream_fill;
  }
  return n;
}

size_t Pipe::fanout_readable(int index) const {
  MutexGuard g(lock_);
  if (!channel_ || index < 0 ||
      index >= static_cast<int>(channel_->extras.size())) {
    return 0;
  }
  return channel_->extras[static_cast<size_t>(index)].unread;
}

uint16_t Pipe::poll_fanout(int index, uint16_t events) const {
  MutexGuard g(lock_);
  if (!channel_ || index < 0 ||
      index >= static_cast<int>(channel_->extras.size()) ||
      !channel_->extras[static_cast<size_t>(index)].live) {
    return DAVEOS_POLLNVAL;
  }
  const PipeReader& extra = channel_->extras[static_cast<size_t>(index)];
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 &&
      (extra.unread > 0 || extra.held_valid || fd_used_ > 0 || nwriters_ == 0)) {
    rev = static_cast<uint16_t>(rev | DAVEOS_POLLIN);
  }
  if (nwriters_ == 0 && extra.unread == 0 && !extra.held_valid && fd_used_ == 0) {
    rev = static_cast<uint16_t>(rev | DAVEOS_POLLHUP);
  }
  return rev;
}

void Pipe::close_fanout(int index) {
  Thread* wake = nullptr;
  std::string name;
  int sid = -1;
  subspace::Subscriber sub;
  {
    MutexGuard g(lock_);
    if (!channel_ || index < 0 ||
        index >= static_cast<int>(channel_->extras.size())) {
      return;
    }
    PipeReader& extra = channel_->extras[static_cast<size_t>(index)];
    if (!extra.live) {
      return;
    }
    extra.live = false;
    release_reader_held(extra);
    if (extra.wait != nullptr) {
      wake = extra.wait;
      thread_complete_io(*wake, -DAVEOS_EIO);
      clear_fanout_wait(extra);
    }
    name = channel_->name;
    sid = extra.sub.id();
    sub = std::move(extra.sub);
  }
  if (wake != nullptr) {
    scheduler.wake(*wake);
  }
  for (;;) {
    auto msg = sub.read_message(/*wait=*/false);
    if (!msg) {
      break;
    }
    (void)sub.release_message(*msg);
  }
  {
    subspace::Subscriber drop = std::move(sub);
  }
  if (sid >= 0 && subspace::Server::instance().ready()) {
    (void)subspace::Server::instance().channels().remove_subscriber(
        name, sid, socket_owned_);
  }
}

KResult<int64_t> Pipe::read_channel(uintptr_t user_buf, size_t len) {
  if (!socket_owned_ && Process::current != nullptr) {
    (void)map_channel(Process::current);
  }
  bool kick_writer = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    flush_stream_locked();
    bool saw = false;
    auto got = copy_channel_locked(user_buf, len, nullptr, &saw);
    if (!got) {
      result = kerr_t<int64_t>(got.error());
    } else if (*got > 0 || saw) {
      result = static_cast<int64_t>(*got);
      kick_writer = true;
    } else if (nwriters_ == 0) {
      result = int64_t{0};
    } else if (reader_wait_ != nullptr || io_nonblock_now() ||
               scheduler.current == nullptr || Process::current == nullptr) {
      result = kerr_t<int64_t>(KError::Again);
    } else {
      arm_reader(user_buf, len);
      result = kerr_t<int64_t>(KError::IoBlock);
    }
  }
  if (kick_writer) {
    try_complete_writer();
    wake_pollers();
  }
  return result;
}

KResult<int64_t> Pipe::write_channel(uintptr_t user_buf, size_t len) {
  if (!socket_owned_ && Process::current != nullptr) {
    (void)map_channel(Process::current);
  }
  for (;;) {
    bool kick_reader = false;
    bool need_slot = false;
    bool retry = false;
    KResult<int64_t> result = int64_t{0};
    {
      MutexGuard g(lock_);
      if (nreaders_ == 0) {
        result = int64_t{-DAVEOS_EPIPE};
      } else if (packet_ && len > capacity_) {
        result = kerr_t<int64_t>(KError::Inval);
      } else if (writer_wait_ != nullptr) {
        result = kerr_t<int64_t>(KError::Again);
      } else if (lease_at(Process::current, user_buf, len)) {
        if (len > capacity_) {
          result = kerr_t<int64_t>(KError::Inval);
        } else if (used_ > capacity_ - len) {
          if ((packet_ && !channel_->pub.reliable()) || io_nonblock_now() ||
              scheduler.current == nullptr || Process::current == nullptr) {
            result = kerr_t<int64_t>(KError::Again);
          } else {
            arm_writer(user_buf, len);
            result = kerr_t<int64_t>(KError::IoBlock);
          }
        } else {
          channel_->record_sender(Process::current);
          auto ordinal = channel_->pub.publish_message(len);
          if (!ordinal) {
            result = kerr_t<int64_t>(KError::Fault);
          } else {
            channel_->lease_owner = nullptr;
            account_published_locked(len);
            wake_slot_waiters();
            kick_reader = true;
            result = static_cast<int64_t>(len);
          }
        }
      } else if (channel_->pub.has_pending() &&
                 channel_->lease_owner != nullptr &&
                 channel_->lease_owner != scheduler.current) {
        if ((packet_ && !channel_->pub.reliable()) || io_nonblock_now() ||
            scheduler.current == nullptr) {
          result = kerr_t<int64_t>(KError::Again);
        } else {
          arm_writer(user_buf, len);
          result = kerr_t<int64_t>(KError::IoBlock);
        }
      } else {
        if (channel_->stream_fill > 0 &&
            channel_->stream_fill >= channel_->stream_cap) {
          flush_stream_locked();
        }
        bool parked = false;
        if (channel_->stream_fill > 0 && channel_->lease_owner == nullptr) {
          auto appended = append_stream_locked(nullptr, user_buf, len);
          if (appended && *appended > 0) {
            kick_reader = true;
            result = static_cast<int64_t>(*appended);
            parked = true;
          } else if (!appended && appended.error() == KError::Fault) {
            result = kerr_t<int64_t>(KError::Fault);
            parked = true;
          }
        }
        if (!parked) {
          size_t occupied = used_ + channel_->stream_fill;
          size_t space = capacity_ > occupied ? capacity_ - occupied : 0;
          if (space == 0 || (packet_ && space < len)) {
            if ((packet_ && !channel_->pub.reliable()) || io_nonblock_now() ||
                scheduler.current == nullptr || Process::current == nullptr) {
              result = kerr_t<int64_t>(KError::Again);
            } else {
              arm_writer(user_buf, len);
              result = kerr_t<int64_t>(KError::IoBlock);
            }
          } else if (channel_->stream_fill > 0) {
            flush_stream_locked();
            kick_reader = true;
            retry = true;
          } else if (!slots_free(*channel_) && !channel_->pub.has_pending()) {
            need_slot = true;
          } else if (channel_->pub.has_pending() &&
                     channel_->lease_owner != nullptr) {
            if (io_nonblock_now() || scheduler.current == nullptr) {
              result = kerr_t<int64_t>(KError::Again);
            } else {
              arm_writer(user_buf, len);
              result = kerr_t<int64_t>(KError::IoBlock);
            }
          } else {
            size_t n = packet_ ? len : (len < space ? len : space);
            auto lease = channel_->pub.get_message_buffer(n, /*wait=*/false);
            if (!lease) {
              if (lease.error() != KError::Again) {
                result = kerr_t<int64_t>(lease.error());
              } else {
                need_slot = true;
              }
            } else if (lease->payload == nullptr ||
                       !UAccess::copyin(lease->payload, user_buf, n)) {
              channel_->pub.cancel_publish();
              channel_->lease_owner = nullptr;
              wake_slot_waiters();
              result = kerr_t<int64_t>(KError::Fault);
            } else if (!packet_ && n < lease->capacity) {
              channel_->record_sender(Process::current);
              channel_->stream_payload = lease->payload;
              channel_->stream_cap = lease->capacity;
              channel_->stream_fill = n;
              kick_reader = true;
              result = static_cast<int64_t>(n);
            } else {
              channel_->record_sender(Process::current);
              auto ordinal = channel_->pub.publish_message(n);
              if (!ordinal) {
                result = kerr_t<int64_t>(KError::Fault);
              } else {
                channel_->lease_owner = nullptr;
                account_published_locked(n);
                wake_slot_waiters();
                kick_reader = true;
                result = static_cast<int64_t>(n);
              }
            }
          }
        }
      }
    }
    if (need_slot) {
      if ((packet_ && channel_ && !channel_->pub.reliable()) ||
          io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      }
      if (auto st = wait_pub_slot(); !st) {
        return kerr_t<int64_t>(st.error());
      }
      continue;
    }
    if (kick_reader) {
      try_complete_reader();
      try_complete_writer();
      wake_pollers();
    }
    if (retry) {
      continue;
    }
    return result;
  }
}

KStatus Pipe::try_write_channel(const void* src, size_t src_len,
                                uintptr_t user_tail, size_t tail_len,
                                bool tail_is_kernel) {
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  const size_t len = src_len + tail_len;
  bool kick = false;
  KStatus result = kok();
  {
    MutexGuard g(lock_);
    if (channel_ && channel_->stream_fill > 0) {
      flush_stream_locked();
      kick = true;
    }
    if (nreaders_ == 0) {
      result = kerr(KError::Inval);
    } else if (len > capacity_ - used_ || channel_->pub.has_pending() ||
               !channel_->pub.slot_ready()) {
      result = kerr(KError::Again);
    } else {
      auto lease = channel_->pub.get_message_buffer(len, /*wait=*/false);
      if (!lease) {
        result = kerr(lease.error() == KError::Again ? KError::Again
                                                     : lease.error());
      } else if (lease->payload == nullptr) {
        channel_->pub.cancel_publish();
        channel_->lease_owner = nullptr;
        wake_slot_waiters();
        result = kerr(KError::Fault);
      } else if (tail_len != 0 && !tail_is_kernel &&
                 !UAccess::copyin(static_cast<uint8_t*>(lease->payload) +
                                      src_len,
                                  user_tail, tail_len)) {
        channel_->pub.cancel_publish();
        channel_->lease_owner = nullptr;
        wake_slot_waiters();
        result = kerr(KError::Fault);
      } else {
        if (tail_len != 0 && tail_is_kernel) {
          memcpy(static_cast<uint8_t*>(lease->payload) + src_len,
                 reinterpret_cast<const void*>(user_tail), tail_len);
        }
        memcpy(lease->payload, src, src_len);
        channel_->record_sender(Process::current);
        auto ordinal = channel_->pub.publish_message(len);
        if (!ordinal) {
          result = kerr(KError::Fault);
        } else {
          account_published_locked(len);
          wake_slot_waiters();
          kick = true;
        }
      }
    }
  }
  if (kick) {
    try_complete_reader();
    wake_pollers();
  }
  return result;
}

KStatus Pipe::try_write_message(const void* head, size_t head_len,
                                uintptr_t user_tail, size_t tail_len,
                                bool tail_is_kernel) {
  if (!channel_) {
    return kerr(KError::Notsup);
  }
  return try_write_channel(head, head_len, user_tail, tail_len, tail_is_kernel);
}

KResult<int64_t> Pipe::write_kbuf(const void* src, size_t len) {
  if ((len > 0 && src == nullptr) || !channel_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (packet_ && len > capacity_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const void* bytes = len == 0 ? "" : src;
  for (;;) {
    KStatus st = try_write_channel(bytes, len);
    if (st) {
      return static_cast<int64_t>(len);
    }
    if (st.error() == KError::Inval) {
      return int64_t{-DAVEOS_EPIPE};
    }
    if (st.error() != KError::Again) {
      return kerr_t<int64_t>(st.error());
    }
    if ((packet_ && !channel_->pub.reliable()) || io_nonblock_now() ||
        scheduler.current == nullptr || Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    if (auto w = wait_pub_slot(); !w) {
      return kerr_t<int64_t>(w.error());
    }
  }
}

uint16_t Pipe::poll_channel(bool write_end, uint16_t events) const {
  MutexGuard g(lock_);
  /* A read publishes the slot that small writes are being packed into. If
   * that were the only slot left, reading would make a writable stream block,
   * and a thread that polls both ends of a socket would hang in the write
   * that POLLOUT promised. So only a slot that a read cannot take counts. */
  bool slot = channel_->stream_fill > 0 ? channel_->pub.unclaimed_slot_ready()
                                        : channel_->pub.slot_ready();
  size_t occupied = used_ + channel_->stream_fill;
  bool byte_space = occupied < capacity_;
  uint16_t rev = 0;
  if (write_end) {
    if ((events & DAVEOS_POLLOUT) != 0 &&
        ((byte_space && slot) || (!socket_owned_ && fd_used_ < PIPE_FD_QUEUE) ||
         nreaders_ == 0)) {
      rev = static_cast<uint16_t>(rev | DAVEOS_POLLOUT);
    }
    if (nreaders_ == 0) {
      rev = static_cast<uint16_t>(rev | DAVEOS_POLLERR);
    }
  } else {
    if ((events & DAVEOS_POLLIN) != 0 &&
        (used_ > 0 || channel_->stream_fill > 0 || channel_->held_valid ||
         fd_used_ > 0 || nwriters_ == 0)) {
      rev = static_cast<uint16_t>(rev | DAVEOS_POLLIN);
    }
    if (nwriters_ == 0 && used_ == 0 && channel_->stream_fill == 0 &&
        !channel_->held_valid && fd_used_ == 0) {
      rev = static_cast<uint16_t>(rev | DAVEOS_POLLHUP);
    }
  }
  return rev;
}

int64_t Pipe::fcntl_channel(int cmd, int64_t arg) {
  constexpr int kSet = 1031; /* F_SETPIPE_SZ */
  constexpr int kGet = 1032; /* F_GETPIPE_SZ */
  if (cmd == kGet) {
    MutexGuard g(lock_);
    return static_cast<int64_t>(capacity_);
  }
  if (cmd != kSet) {
    return -DAVEOS_EINVAL;
  }
  if (arg <= 0) {
    return -DAVEOS_EINVAL;
  }
  bool too_big = false;
  size_t neu = round_pipe_size(static_cast<uint64_t>(arg), &too_big);
  if (too_big || neu == 0 || neu > PIPE_CAP_MAX) {
    return -DAVEOS_EPERM;
  }
  bool grew = false;
  {
    MutexGuard g(lock_);
    if (neu == capacity_) {
      return static_cast<int64_t>(neu);
    }
    /* Accepted stream bytes count against capacity even before publication. */
    if (used_ + channel_->stream_fill > neu) {
      return -DAVEOS_EBUSY;
    }
    grew = neu > capacity_;
    capacity_ = neu;
  }
  if (grew) {
    try_complete_writer();
    wake_pollers();
  }
  return static_cast<int64_t>(neu);
}

KResult<uintptr_t> Pipe::get_buffer(size_t size, uint64_t* cap_out) {
  if (!channel_) {
    return kerr_t<uintptr_t>(KError::Notsup);
  }
  if (size == 0) {
    size = PIPE_BUF_DEFAULT;
  }
  if (size > PIPE_CAP_MAX) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  Process* proc = Process::current;
  if (proc == nullptr) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  if (auto st = map_channel(proc); !st) {
    return kerr_t<uintptr_t>(st.error());
  }
  for (;;) {
    subspace::Publisher::SlotLease lease{};
    bool waiting = false;
    bool flushed = false;
    {
      MutexGuard g(lock_);
      if (channel_->stream_fill > 0) {
        flush_stream_locked();
        flushed = true;
      }
    }
    if (flushed) {
      try_complete_reader();
      wake_pollers();
    }
    {
      MutexGuard g(lock_);
      size_t occupied = used_ + channel_->stream_fill;
      if (occupied >= capacity_) {
        if (io_nonblock_now() || scheduler.current == nullptr) {
          return kerr_t<uintptr_t>(KError::Again);
        }
        waiting = true;
      } else if (channel_->pub.has_pending() && channel_->lease_owner != nullptr &&
          channel_->lease_owner != scheduler.current) {
        if (io_nonblock_now() || scheduler.current == nullptr) {
          return kerr_t<uintptr_t>(KError::Again);
        }
        waiting = true;
      } else {
        auto got = channel_->pub.get_message_buffer(size, /*wait=*/false);
        if (!got) {
          if (got.error() != KError::Again) {
            return kerr_t<uintptr_t>(got.error());
          }
          if (io_nonblock_now() || scheduler.current == nullptr) {
            return kerr_t<uintptr_t>(KError::Again);
          }
          waiting = true;
        } else {
          lease = *got;
          channel_->lease_owner = scheduler.current;
        }
      }
    }
    if (waiting) {
      if (auto st = wait_pub_slot(); !st) {
        return kerr_t<uintptr_t>(st.error());
      }
      continue;
    }
    if (auto st = map_channel(proc); !st) {
      MutexGuard g(lock_);
      if (channel_ && channel_->lease_owner == scheduler.current &&
          channel_->pub.has_pending() &&
          channel_->pub.pending_slot() == lease.slot_id) {
        channel_->pub.cancel_publish();
        channel_->lease_owner = nullptr;
        wake_slot_waiters();
      }
      return kerr_t<uintptr_t>(st.error());
    }
    uintptr_t va = 0;
    uint64_t cap = lease.capacity;
    {
      MutexGuard g(lock_);
      if (!channel_->pub.has_pending() ||
          channel_->pub.pending_slot() != lease.slot_id ||
          channel_->pub.pending_buffer_index() != lease.buffer_index) {
        if (channel_->lease_owner == scheduler.current) {
          channel_->lease_owner = nullptr;
          wake_slot_waiters();
        }
        continue;
      }
      va = slot_user(channel_->pub.channel(), proc, lease.buffer_index,
                     lease.slot_id);
      if (va != 0) {
        cap = channel_->pub.pending_capacity();
      } else {
        channel_->pub.cancel_publish();
        channel_->lease_owner = nullptr;
        wake_slot_waiters();
      }
    }
    if (va == 0) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    lease.capacity = cap;
    if (cap_out != nullptr) {
      *cap_out = lease.capacity;
    }
    return va;
  }
}
