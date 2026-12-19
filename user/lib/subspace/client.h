#pragma once

/*
 * DaveOS Subspace C++ client — public API aligned with upstream Subspace
 * (Client / Publisher / Subscriber / Message / Options).
 *
 * Differences from upstream for the DaveOS port:
 *  - No absl (Status / StatusOr are local).
 *  - No C++17 co::Coroutine / AsyncWaiter arguments on Wait().
 *  - C++20 WaitAsync() returns co20::ValueTask<Status>.
 *  - Local-only subset (no bridge / tunnel / mux / vchan).
 *  - Zero-copy via GetMessageBuffer / PublishMessage and ReadMessage.
 *  - Explicit publisher buffer leases (AcquireScopedBufferLease).
 */

#include "co20.h"
#include "options.h"
#include "status.h"
#include "subspace.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include <sys/poll.h>

namespace subspace {

class Client;
class ClientImpl;
class Publisher;
class Subscriber;

struct ChannelInfo {
  std::string channel_name;
  int num_publishers = 0;
  int num_subscribers = 0;
  SlotSizeType slot_size = 0;
  int num_slots = 0;
  bool reliable = false;
};

/* Zero-copy message. RAII: destructor releases the subscriber hold. */
class Message {
 public:
  Message() = default;
  ~Message();

  Message(const Message&) = delete;
  Message& operator=(const Message&) = delete;
  Message(Message&& o) noexcept;
  Message& operator=(Message&& o) noexcept;

  void Reset();

  size_t length = 0;
  const void* buffer = nullptr;
  uint64_t ordinal = 0;
  uint64_t timestamp = 0;
  int32_t slot_id = -1;
  int buffer_index = -1;
  bool checksum_error = false;

 private:
  friend class Subscriber;
  friend class Publisher;
  Subscriber* owner_ = nullptr; /* non-owning; releases hold on Reset */
  bool owned_ = false;
};

struct PublisherBufferLease {
  void* buffer = nullptr;
  size_t buffer_size = 0;
  int32_t slot_id = -1;
  uint64_t lease_id = 0;
  int buffer_index = -1;

  [[nodiscard]] explicit operator bool() const { return buffer != nullptr; }
};

class ScopedPublisherBufferLease;

class Publisher {
 public:
  Publisher() = default;
  ~Publisher();
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  Publisher(Publisher&& o) noexcept;
  Publisher& operator=(Publisher&& o) noexcept;

  /*
   * Zero-copy publish: claim a writable SHM buffer, fill it, then
   * PublishMessage(|message_size|). |max_size| of -1 (default) means the
   * current slot size.
   */
  [[nodiscard]] StatusOr<void*> GetMessageBuffer(SlotSizeType max_size = -1);
  [[nodiscard]] StatusOr<std::span<std::byte>> GetMessageBufferSpan(
      SlotSizeType max_size = -1);
  [[nodiscard]] StatusOr<Message> PublishMessage(int64_t message_size);

  /*
   * Pass file descriptors the way SCM_RIGHTS does on a UNIX socket, using
   * this channel instead of a side channel. The slot payload is the
   * sending thread's tid, then the descriptor count, then the descriptors.
   * Fails when that header plus |fds| does not fit in the slot. Returns
   * the published ordinal.
   */
  [[nodiscard]] StatusOr<uint64_t> WriteFds(std::span<const int> fds);
  [[nodiscard]] StatusOr<uint64_t> write_fds(std::span<const int> fds) {
    return WriteFds(fds);
  }

  void CancelPublish();

  /* Explicit multi-slot leases (do not mix with GetMessageBuffer). */
  [[nodiscard]] StatusOr<PublisherBufferLease> AcquireBufferLease();
  [[nodiscard]] StatusOr<PublisherBufferLease> ReclaimBufferLease(
      int32_t slot_id);
  [[nodiscard]] StatusOr<ScopedPublisherBufferLease> AcquireScopedBufferLease();
  [[nodiscard]] StatusOr<ScopedPublisherBufferLease> ReclaimScopedBufferLease(
      int32_t slot_id);
  [[nodiscard]] StatusOr<Message> PublishBufferLease(
      const PublisherBufferLease& lease, int64_t message_size);
  [[nodiscard]] Status ReleaseBufferLease(const PublisherBufferLease& lease);

  /* Blocking wait for a reliable publisher free slot (or interrupt fd). */
  [[nodiscard]] Status Wait();
  [[nodiscard]] Status Wait(std::chrono::nanoseconds timeout);
  [[nodiscard]] StatusOr<int> Wait(int interrupt_fd);
  [[nodiscard]] StatusOr<int> Wait(int interrupt_fd,
                                   std::chrono::nanoseconds timeout);

  /* C++20 coroutine wait — co_await pub.WaitAsync(). */
  [[nodiscard]] co20::StatusTask WaitAsync();
  [[nodiscard]] co20::StatusTask WaitAsync(std::chrono::nanoseconds timeout);

  [[nodiscard]] pollfd GetPollFd() const;
  [[nodiscard]] int GetFileDescriptor() const;
  [[nodiscard]] int GetRetirementFd() const;

  [[nodiscard]] std::string Name() const;
  [[nodiscard]] bool IsReliable() const;
  [[nodiscard]] bool IsFixedSize() const;
  [[nodiscard]] SlotSizeType SlotSize() const;
  [[nodiscard]] int32_t NumSlots() const;
  [[nodiscard]] int32_t ChecksumSize() const;
  [[nodiscard]] int32_t MetadataSize() const;
  [[nodiscard]] std::span<std::byte> GetMetadata();

 private:
  friend class ClientImpl;
  friend class ScopedPublisherBufferLease;
  Publisher(std::shared_ptr<ClientImpl> client, SubspacePublisher raw);
  Status RefreshTriggers();

  std::shared_ptr<ClientImpl> client_;
  SubspacePublisher raw_{};
  bool open_ = false;
};

/* RAII lease: Release/Publish invalidate; destructor releases if still held. */
class ScopedPublisherBufferLease {
 public:
  ScopedPublisherBufferLease() = default;
  ~ScopedPublisherBufferLease();
  ScopedPublisherBufferLease(const ScopedPublisherBufferLease&) = delete;
  ScopedPublisherBufferLease& operator=(const ScopedPublisherBufferLease&) =
      delete;
  ScopedPublisherBufferLease(ScopedPublisherBufferLease&& o) noexcept;
  ScopedPublisherBufferLease& operator=(ScopedPublisherBufferLease&& o) noexcept;

  [[nodiscard]] explicit operator bool() const {
    return lease_.buffer != nullptr;
  }
  [[nodiscard]] void* buffer() const { return lease_.buffer; }
  [[nodiscard]] size_t buffer_size() const { return lease_.buffer_size; }
  [[nodiscard]] int32_t slot_id() const { return lease_.slot_id; }
  [[nodiscard]] uint64_t lease_id() const { return lease_.lease_id; }

  [[nodiscard]] StatusOr<Message> Publish(int64_t message_size);
  [[nodiscard]] Status Release();

 private:
  friend class Publisher;
  ScopedPublisherBufferLease(Publisher* owner, PublisherBufferLease lease);
  void Invalidate();

  Publisher* owner_ = nullptr;
  PublisherBufferLease lease_{};
};

class Subscriber {
 public:
  Subscriber() = default;
  ~Subscriber();
  Subscriber(const Subscriber&) = delete;
  Subscriber& operator=(const Subscriber&) = delete;
  Subscriber(Subscriber&& o) noexcept;
  Subscriber& operator=(Subscriber&& o) noexcept;

  /*
   * Zero-copy read. |buffer| points into SHM. Message destructor (or
   * ClearActiveMessage / next ReadMessage) releases the hold.
   * With no message available and non-waiting path, returns ok Message
   * with length == 0 (upstream semantics).
   * A subscriber that joins after messages were published still sees every
   * message currently in the ring with kReadNext.
   */
  [[nodiscard]] StatusOr<Message> ReadMessage(
      ReadMode mode = ReadMode::kReadNext,
      ClearTrigger clear_trigger = ClearTrigger::kClearTrigger);

  /*
   * Receive descriptors published by WriteFds. The sender tid and the
   * descriptor count lead the payload. The descriptors are duplicated into
   * this process with one pidfd_open and one pidfd_getfds and stored in
   * |fds|. Returns the number of bytes written. Fails when |fds| cannot
   * hold every received descriptor.
   */
  [[nodiscard]] StatusOr<size_t> ReadFds(std::span<int> fds);
  /* |buf| is the same output as ReadFds, sized in bytes. */
  [[nodiscard]] StatusOr<size_t> read_fds(void* buf, size_t max_bytes);

  void ClearActiveMessage();
  /* Release a held zero-copy message (also done by Message destructor). */
  void ReleaseMessage(const Message& msg);

  [[nodiscard]] Status Wait();
  [[nodiscard]] Status Wait(std::chrono::nanoseconds timeout);
  [[nodiscard]] StatusOr<int> Wait(int interrupt_fd);
  [[nodiscard]] StatusOr<int> Wait(int interrupt_fd,
                                   std::chrono::nanoseconds timeout);

  [[nodiscard]] co20::StatusTask WaitAsync();
  [[nodiscard]] co20::StatusTask WaitAsync(std::chrono::nanoseconds timeout);

  [[nodiscard]] pollfd GetPollFd() const;
  [[nodiscard]] int GetFileDescriptor() const;

  [[nodiscard]] std::string Name() const;
  [[nodiscard]] bool IsReliable() const;
  [[nodiscard]] SlotSizeType SlotSize() const;
  [[nodiscard]] int32_t NumSlots() const;
  [[nodiscard]] int32_t ChecksumSize() const;
  [[nodiscard]] int32_t MetadataSize() const;
  [[nodiscard]] std::span<const std::byte> GetMetadata();

 private:
  friend class ClientImpl;
  friend class Message;
  Subscriber(std::shared_ptr<ClientImpl> client, SubspaceSubscriber raw,
              SubscriberOptions opts);

  void ReleaseHeld(int slot_id);

  std::shared_ptr<ClientImpl> client_;
  SubspaceSubscriber raw_{};
  SubscriberOptions opts_{};
  bool open_ = false;
};

class ClientImpl : public std::enable_shared_from_this<ClientImpl> {
 public:
  ClientImpl() = default;
  ~ClientImpl();

  [[nodiscard]] Status Init(const std::string& client_name = "");
  [[nodiscard]] const std::string& GetName() const { return name_; }

  [[nodiscard]] StatusOr<Publisher> CreatePublisher(
      const std::string& channel_name, SlotSizeType slot_size, int num_slots,
      const PublisherOptions& opts = PublisherOptions());
  [[nodiscard]] StatusOr<Publisher> CreatePublisher(
      const std::string& channel_name,
      const PublisherOptions& opts = PublisherOptions());
  [[nodiscard]] StatusOr<Subscriber> CreateSubscriber(
      const std::string& channel_name,
      const SubscriberOptions& opts = SubscriberOptions());

  [[nodiscard]] StatusOr<ChannelInfo> GetChannelInfo(
      const std::string& channel_name);

  SubspaceClient* c_client() { return &client_; }

 private:
  friend class Publisher;
  friend class Subscriber;
  friend class Message;

  SubspaceClient client_{};
  std::string name_;
  bool inited_ = false;
};

class Client {
 public:
  Client() : impl_(std::make_shared<ClientImpl>()) {}
  ~Client() = default;

  [[nodiscard]] static StatusOr<std::shared_ptr<Client>> Create(
      const std::string& client_name = "") {
    auto c = std::make_shared<Client>();
    if (auto st = c->Init(client_name); !st) {
      return st;
    }
    return c;
  }

  [[nodiscard]] Status Init(const std::string& client_name = "") {
    return impl_->Init(client_name);
  }
  [[nodiscard]] const std::string& GetName() const { return impl_->GetName(); }

  [[nodiscard]] StatusOr<Publisher> CreatePublisher(
      const std::string& channel_name, SlotSizeType slot_size, int num_slots,
      const PublisherOptions& opts = PublisherOptions()) {
    return impl_->CreatePublisher(channel_name, slot_size, num_slots, opts);
  }
  [[nodiscard]] StatusOr<Publisher> CreatePublisher(
      const std::string& channel_name,
      const PublisherOptions& opts = PublisherOptions()) {
    return impl_->CreatePublisher(channel_name, opts);
  }
  [[nodiscard]] StatusOr<Subscriber> CreateSubscriber(
      const std::string& channel_name,
      const SubscriberOptions& opts = SubscriberOptions()) {
    return impl_->CreateSubscriber(channel_name, opts);
  }
  [[nodiscard]] StatusOr<ChannelInfo> GetChannelInfo(
      const std::string& channel_name) {
    return impl_->GetChannelInfo(channel_name);
  }

 private:
  std::shared_ptr<ClientImpl> impl_;
};

}  // namespace subspace
