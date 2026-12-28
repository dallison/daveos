#pragma once

#include "device.h"
#include "kref.h"
#include "kresult.h"
#include "poll_wait.h"
#include "vfs.h"

#include <cstdint>
#include <memory>
#include <string_view>

#define DAVEOS_IN_ACCESS 0x00000001u
#define DAVEOS_IN_MODIFY 0x00000002u
#define DAVEOS_IN_ATTRIB 0x00000004u
#define DAVEOS_IN_CLOSE_WRITE 0x00000008u
#define DAVEOS_IN_CLOSE_NOWRITE 0x00000010u
#define DAVEOS_IN_OPEN 0x00000020u
#define DAVEOS_IN_MOVED_FROM 0x00000040u
#define DAVEOS_IN_MOVED_TO 0x00000080u
#define DAVEOS_IN_CREATE 0x00000100u
#define DAVEOS_IN_DELETE 0x00000200u
#define DAVEOS_IN_DELETE_SELF 0x00000400u
#define DAVEOS_IN_MOVE_SELF 0x00000800u
#define DAVEOS_IN_UNMOUNT 0x00002000u
#define DAVEOS_IN_Q_OVERFLOW 0x00004000u
#define DAVEOS_IN_IGNORED 0x00008000u
#define DAVEOS_IN_ONLYDIR 0x01000000u
#define DAVEOS_IN_DONT_FOLLOW 0x02000000u
#define DAVEOS_IN_EXCL_UNLINK 0x04000000u
#define DAVEOS_IN_MASK_ADD 0x20000000u
#define DAVEOS_IN_ISDIR 0x40000000u
#define DAVEOS_IN_ONESHOT 0x80000000u
#define DAVEOS_IN_CLOEXEC 0x80000u
#define DAVEOS_IN_NONBLOCK 0x800u

struct Thread;
class Process;
class Filesystem;

/*
 * One inotify instance. Watches are inode-based; directory watches report
 * the child name. Events are read as packed Linux inotify_event records.
 */
class Inotify : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<Inotify> create(uint32_t flags);
  ~Inotify() override;

  [[nodiscard]] KResult<int> add_watch(Vnode* target, uint32_t mask);
  [[nodiscard]] KStatus rm_watch(int wd);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;
  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] Inotify* as_inotify() override { return this; }

  void note(Vnode* vn, uint32_t mask, std::string_view name, uint32_t cookie);
  void note_id(Filesystem* fs, FsNodeId id, uint32_t mask, std::string_view name,
               uint32_t cookie);
  void drop_inode(Vnode* vn);
  void finish_reader();

  Inotify* next_ = nullptr;
  static Inotify* head_;

 private:
  Inotify() = default;

  struct Watch {
    int wd = 0;
    uint32_t mask = 0;
    bool oneshot = false;
    KRefPtr<Vnode> target;
  };

  struct Event {
    int32_t wd = 0;
    uint32_t mask = 0;
    uint32_t cookie = 0;
    uint32_t len = 0;
    char name[256]{};
  };

  [[nodiscard]] Watch* find_wd(int wd);
  [[nodiscard]] Watch* find_target(const Vnode* vn);
  [[nodiscard]] bool queue_locked(int wd, uint32_t mask, uint32_t cookie,
                                  std::string_view name);
  [[nodiscard]] size_t event_bytes(const Event& ev) const;
  [[nodiscard]] bool copy_event(uintptr_t user_buf, size_t* used, size_t cap,
                                const Event& ev) const;
  [[nodiscard]] KResult<int64_t> drain_locked(uintptr_t user_buf, size_t len);
  void wake_locked();
  void drop_watch_locked(Watch* w, bool ignored);
  static bool cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out);

  uint32_t flags_ = 0;
  int next_wd_ = 1;
  Watch watches_[64]{};
  size_t nwatch_ = 0;
  Event queue_[128]{};
  size_t qhead_ = 0;
  size_t qcount_ = 0;
  bool overflow_ = false;
  PollWaitQueue pollers_;
  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;
};

/* Filesystem event fan-out. Safe to call with a null vnode. */
namespace InotifyNotify {

void created(Vnode* parent, Vnode* child, std::string_view name);
void deleted(Vnode* parent, Vnode* child, std::string_view name);
void moved(Vnode* from_parent, std::string_view from_name, Vnode* to_parent,
           std::string_view to_name, Vnode* node);
void accessed(Vnode* vn);
void modified(Vnode* vn);
void opened(Vnode* vn);
void closed(Vnode* vn, bool writable);
void attrib(Vnode* vn);

}  // namespace InotifyNotify
