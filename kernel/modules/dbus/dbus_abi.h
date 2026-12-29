#pragma once

#include <stdint.h>

// Each open file is a separate bus. Only the trusted socket adapter opens
// this device. No wire frames, file descriptors or user pointers cross it.
namespace broker {
constexpr unsigned long kCall = 0xdb01;
constexpr uint32_t kVersion = 1;
constexpr unsigned kPeers = 32, kNames = 64;
constexpr char kDriver[] = "org.freedesktop.DBus";
constexpr char kDevice[] = "/dev/dbusbroker";

enum class Op : uint32_t {
  Hello, Disconnect, Lookup, Enumerate, Request, Release, Subscribe,
  Unsubscribe, Signal
};

struct Match {
  char sender[256], interface[256], member[256], path[256], arg0[256];
  uint32_t path_namespace, arg_namespace, has_arg;
};

struct Call {
  uint32_t version;
  Op op;
  uint32_t peer, flags;
  char name[256];
  Match match;

  // result is the standard RequestName/ReleaseName reply. Ownership
  // changes include both IDs; zero denotes an absent owner.
  uint32_t result, before, after, count;
  uint32_t recipients[kPeers];
};
}  // namespace broker
