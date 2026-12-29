#pragma once

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

// Use the same Debian libdbus wire codec as the clients. In particular,
// libdbus validates signatures, nested containers, alignment and UTF-8.
// No libdbus connection or daemon is required by the adapter.
namespace wire {
struct Message;
struct Error;
using Bool = uint32_t;
constexpr int kMethod = 1, kReturn = 2, kError = 3, kSignal = 4;

#define WIRE_API(X) \
  X(int, message_demarshal_bytes_needed, (const char*, int)) \
  X(Message*, message_demarshal, (const char*, int, Error*)) \
  X(Bool, message_marshal, (Message*, char**, int*)) \
  X(Message*, message_new, (int)) \
  X(Message*, message_new_signal, (const char*, const char*, const char*)) \
  X(Message*, message_copy, (const Message*)) \
  X(void, message_unref, (Message*)) \
  X(int, message_get_type, (Message*)) \
  X(Bool, message_get_no_reply, (Message*)) \
  X(uint32_t, message_get_serial, (Message*)) \
  X(void, message_set_serial, (Message*, uint32_t)) \
  X(Bool, message_set_reply_serial, (Message*, uint32_t)) \
  X(Bool, message_set_sender, (Message*, const char*)) \
  X(Bool, message_set_destination, (Message*, const char*)) \
  X(Bool, message_set_error_name, (Message*, const char*)) \
  X(const char*, message_get_destination, (Message*)) \
  X(const char*, message_get_interface, (Message*)) \
  X(const char*, message_get_member, (Message*)) \
  X(const char*, message_get_path, (Message*)) \
  X(Bool, message_has_signature, (Message*, const char*)) \
  X(Bool, message_get_args, (Message*, Error*, int, ...)) \
  X(Bool, message_append_args, (Message*, int, ...)) \
  X(Bool, message_contains_unix_fds, (Message*)) \
  X(Bool, validate_bus_name, (const char*, Error*)) \
  X(void, free, (void*))

#define DECLARE(ret, name, args) inline ret (*name) args;
WIRE_API(DECLARE)
#undef DECLARE

inline bool load() {
  void* lib = dlopen("/lib/libdbus-1.so.3", RTLD_NOW);
  if (!lib) {
    fprintf(stderr, "davebusd: %s\n", dlerror());
    return false;
  }
#define RESOLVE(ret, name, args) \
  name = reinterpret_cast<decltype(name)>(dlsym(lib, "dbus_" #name)); \
  if (!name) { fprintf(stderr, "davebusd: missing dbus_" #name "\n"); return false; }
  WIRE_API(RESOLVE)
#undef RESOLVE
  return true;
}
#undef WIRE_API

struct Owned {
  Message* ptr;
  explicit Owned(Message* m) : ptr(m) {}
  ~Owned() { if (ptr) message_unref(ptr); }
  Owned(const Owned&) = delete;
  Owned& operator=(const Owned&) = delete;
};
}  // namespace wire
