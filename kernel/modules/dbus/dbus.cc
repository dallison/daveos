#include "dbus_abi.h"
#include "daveos_syscalls.h"
#include "kmod_api.h"

#include <atomic>
#include <new>
#include <string.h>

namespace {
using namespace broker;
constexpr uint32_t kDev = 250u << 20;
constexpr unsigned kAllowReplacement = 1, kReplace = 2, kNoQueue = 4;

struct Claim {
  uint32_t id, flags;
};

struct Name {
  char text[256];
  Claim queue[kPeers];
  unsigned count;

  uint32_t owner() const { return count ? queue[0].id : 0; }
  void erase(unsigned i) {
    if (i >= count) return;
    for (++i; i < count; ++i) queue[i - 1] = queue[i];
    if (!--count) text[0] = 0;
  }
};

struct Subscription {
  uint32_t id;
  Match rule;
};

// All strings are checked for termination on entry. A namespace only
// matches on a component boundary (e.g. /foo does not match /foobar).
bool equal(const char* a, const char* b, char separator = 0) {
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return !*a && (!*b || *b == separator);
}

bool accepts(const char* field, const char* value) {
  return !*field || equal(field, value);
}

struct Bus {
  std::atomic_flag busy;
  uint32_t serial, peers[kPeers];
  Name names[kNames];
  Subscription subscriptions[128];

  bool active(uint32_t id) const {
    if (!id) return false;
    for (auto p : peers) if (p == id) return true;
    return false;
  }

  uint32_t lookup(const char* name) const {
    if (*name == ':') {
      if (name[1] != '1' || name[2] != '.' || !name[3] || name[3] == '0') return 0;
      uint64_t id = 0;
      for (const char* s = name + 3; *s; ++s) {
        if (*s < '0' || *s > '9') return 0;
        id = id * 10 + (*s - '0');
        if (id > UINT32_MAX) return 0;
      }
      return active(id) ? id : 0;
    }
    for (const Name& n : names) if (n.count && equal(n.text, name)) return n.owner();
    return 0;
  }

  bool matches(const Match& rule, const Match& msg, uint32_t sender) const {
    if (rule.sender[0] && !equal(rule.sender, msg.sender) &&
        (!sender || lookup(rule.sender) != sender)) return false;
    if (!accepts(rule.interface, msg.interface) || !accepts(rule.member, msg.member))
      return false;
    if (rule.path[0] && !equal(rule.path, msg.path, rule.path_namespace ? '/' : 0) &&
        !(rule.path_namespace && equal(rule.path, "/"))) return false;
    return !rule.has_arg || (msg.has_arg &&
           equal(rule.arg0, msg.arg0, rule.arg_namespace ? '.' : 0));
  }

  long claim(Call& c) {
    if (!c.name[0] || c.name[0] == ':' || equal(c.name, kDriver) || c.flags > 7)
      return -DAVEOS_EINVAL;
    Name* entry = nullptr;
    for (Name& n : names) {
      if (!n.count && !entry) entry = &n;
      if (n.count && equal(n.text, c.name)) {
        entry = &n;
        break;
      }
    }
    if (!entry || !entry->count) {
      if (c.op == Op::Release) {
        c.result = 2;  // Non-existent
        return 0;
      }
      if (!entry) return -DAVEOS_ENOMEM;
    }
    Name& n = *entry;
    c.before = n.owner();
    unsigned i = 0;
    while (i < n.count && n.queue[i].id != c.peer) ++i;
    if (c.op == Op::Release) {
      c.result = i < n.count ? 1 : 3;
      n.erase(i);
    } else if (c.before == c.peer) {
      n.queue[0].flags = c.flags;
      c.result = 4;  // Already owner
    } else if (!n.count || ((c.flags & kReplace) && (n.queue[0].flags & kAllowReplacement))) {
      n.erase(i);
      if (n.count && (n.queue[0].flags & kNoQueue)) n.erase(0);
      // One claim per active peer, so the new owner always fits.
      for (unsigned j = n.count; j; --j) n.queue[j] = n.queue[j - 1];
      ++n.count;
      n.queue[0] = {c.peer, c.flags};
      memcpy(n.text, c.name, sizeof(n.text));
      c.result = 1;
    } else if (c.flags & kNoQueue) {
      n.erase(i);
      c.result = 3;  // Exists
    } else {
      if (i == n.count) ++n.count;
      n.queue[i] = {c.peer, c.flags};
      c.result = 2;  // Queued
    }
    c.after = n.owner();
    return 0;
  }

  long dispatch(Call& c) {
    c.result = c.before = c.after = c.count = 0;
    if (c.op == Op::Hello) {
      if (serial == UINT32_MAX) return -DAVEOS_ENOMEM;
      for (auto& p : peers) {
        if (!p) {
          p = ++serial;
          c.peer = p;
          return 0;
        }
      }
      return -DAVEOS_ENOMEM;
    }
    // Only driver-generated broadcasts have peer zero.
    if (!(c.op == Op::Signal && !c.peer) && !active(c.peer)) return -DAVEOS_EINVAL;
    switch (c.op) {
      case Op::Lookup:
        c.result = lookup(c.name);
        return 0;
      case Op::Enumerate:
        if (c.flags >= kNames) return -DAVEOS_EINVAL;
        memcpy(c.name, names[c.flags].text, sizeof(c.name));
        c.result = names[c.flags].owner();
        return 0;
      case Op::Request:
      case Op::Release:
        return claim(c);
      case Op::Disconnect:
        // Drain one ownership change per call to avoid an unbounded event
        // queue. The adapter repeats until result == 0 before reusing a slot.
        for (auto& s : subscriptions) if (s.id == c.peer) s.id = 0;
        for (auto& n : names) {
          for (unsigned i = 0; i < n.count; ++i) {
            if (n.queue[i].id != c.peer) continue;
            if (i == 0) {
              memcpy(c.name, n.text, sizeof(c.name));
              n.erase(0);
              c.before = c.peer;
              c.after = n.owner();
              c.result = 1;
              return 0;
            }
            n.erase(i);
            break;
          }
        }
        for (auto& p : peers) if (p == c.peer) p = 0;
        return 0;
      case Op::Subscribe:
        for (auto& s : subscriptions) {
          if (!s.id) {
            s.id = c.peer;
            s.rule = c.match;
            return 0;
          }
        }
        return -DAVEOS_ENOMEM;
      case Op::Unsubscribe:
        for (auto& s : subscriptions) {
          if (s.id != c.peer) continue;
          const auto* a = reinterpret_cast<const unsigned char*>(&s.rule);
          const auto* b = reinterpret_cast<const unsigned char*>(&c.match);
          unsigned i = 0;
          while (i < sizeof(Match) && a[i] == b[i]) ++i;
          if (i == sizeof(Match)) {
            s.id = 0;
            c.result = 1;
            break;
          }
        }
        return 0;
      case Op::Signal:
        for (const auto& s : subscriptions) {
          if (!s.id || !matches(s.rule, c.match, c.peer)) continue;
          unsigned i = 0;
          while (i < c.count && c.recipients[i] != s.id) ++i;
          if (i == c.count) c.recipients[c.count++] = s.id;
        }
        return 0;
      default:
        return -DAVEOS_EINVAL;
    }
  }
};

void* open_bus(void*) {
  void* bus = daveos_malloc(sizeof(Bus));
  return bus ? new (bus) Bus{} : nullptr;
}

void close_bus(void* cookie) {
  static_cast<Bus*>(cookie)->~Bus();
  daveos_free(cookie);
}

long call(void* cookie, unsigned long req, unsigned long long arg) {
  if (req != kCall) return -DAVEOS_ENOTSUP;
  Call c;
  if (daveos_copyin(&c, arg, sizeof(c))) return -DAVEOS_EFAULT;
  const Match& m = c.match;
  if (c.version != kVersion || c.name[255] || m.sender[255] || m.interface[255] ||
      m.member[255] || m.path[255] || m.arg0[255] || m.path_namespace > 1 ||
      m.arg_namespace > 1 || m.has_arg > 1) return -DAVEOS_EINVAL;
  auto* bus = static_cast<Bus*>(cookie);
  if (bus->busy.test_and_set(std::memory_order_acquire)) return -DAVEOS_EAGAIN;
  long rc = bus->dispatch(c);
  bus->busy.clear(std::memory_order_release);
  if (rc) return rc;
  return daveos_copyout(arg, &c, sizeof(c)) ? -DAVEOS_EFAULT : 0;
}
}  // namespace

extern "C" {
extern const char daveos_mod_name[] = "dbus";

int daveos_mod_init() {
  DaveosChrOps ops{};
  ops.open = open_bus;
  ops.release = close_bus;
  ops.ioctl = call;
  if (daveos_chr_add_privileged(kDev, "dbusbroker", &ops)) return -1;
  int rc = daveos_mknod_chr(kDevice, kDev, 0600);
  if (rc && rc != -DAVEOS_EEXIST) {
    daveos_chr_remove(kDev);
    return -1;
  }
  return 0;
}

void daveos_mod_exit() { daveos_chr_remove(kDev); }
}
