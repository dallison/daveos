#include "bus.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace dbus {
using namespace wire;
using broker::Call;
using broker::Op;
using broker::kDriver;

namespace {
constexpr char kPath[] = "/org/freedesktop/DBus";

bool same(const char* a, const char* b) {
  return a && b && strcmp(a, b) == 0;
}

bool field(char* dst, const char* value) {
  if (!value || strlen(value) >= 256) return false;
  memcpy(dst, value, strlen(value) + 1);
  return true;
}

// Chromium uses quoted signal predicates. Reject unsupported keys and
// duplicate predicates rather than silently broadening a subscription.
bool parse_rule(const char* text, broker::Match& m) {
  if (strlen(text) > 2048) return false;
  bool type = false;
  const char* s = text;
  while (*s) {
    s += strspn(s, " \t");
    const char* start = s;
    s += strcspn(s, " \t=");
    std::string key(start, s - start);
    s += strspn(s, " \t");
    if (*s++ != '=') return false;
    s += strspn(s, " \t");
    if (*s++ != '\'') return false;
    start = s;
    while (*s && *s != '\'') ++s;
    if (!*s || s - start > 255) return false;
    std::string value(start, s - start);
    ++s;
    if (key == "type") {
      if (type || value != "signal") return false;
      type = true;
    } else if (key == "arg0" || key == "arg0namespace") {
      if (m.has_arg || (value.empty() && key == "arg0namespace")) return false;
      m.has_arg = 1;
      m.arg_namespace = key == "arg0namespace";
      field(m.arg0, value.c_str());
    } else {
      char* dest = nullptr;
      if (key == "sender") dest = m.sender;
      if (key == "member") dest = m.member;
      if (key == "interface") dest = m.interface;
      if (key == "path" || key == "path_namespace") {
        dest = m.path;
        m.path_namespace = key == "path_namespace";
      }
      if (!dest || *dest || value.empty() || !field(dest, value.c_str())) return false;
    }
    s += strspn(s, " \t");
    if (*s && (*s++ != ',' || !*s)) return false;
  }
  return true;
}
}  // namespace

void Peer::queue(const char* data, size_t size) {
  if (dead || size > 2 * kMaxMessage - output.size()) {
    dead = true;
    return;
  }
  output.append(data, size);
}

void Peer::send(Message* m) {
  char* data = nullptr;
  int size = 0;
  if (!message_marshal(m, &data, &size)) {
    dead = true;
    return;
  }
  queue(data, size);
  wire::free(data);
}

bool Bus::invoke(Call& c) {
  c.version = broker::kVersion;
  return ioctl(device, broker::kCall, &c) == 0;
}

Peer* Bus::peer(uint32_t id) {
  if (id) for (auto& p : peers) if (p.id == id) return &p;
  return nullptr;
}

void Bus::stamp(Message* m, const char* destination) {
  if (++serial == 0) ++serial;
  message_set_serial(m, serial);
  message_set_sender(m, kDriver);
  if (destination) message_set_destination(m, destination);
}

void Bus::broadcast(uint32_t sender, const char* from, Message* m) {
  Call c{};
  c.op = Op::Signal;
  c.peer = sender;
  auto& r = c.match;
  if (!field(r.sender, from) || !field(r.interface, message_get_interface(m)) ||
      !field(r.member, message_get_member(m)) || !field(r.path, message_get_path(m))) return;
  const char* first = nullptr;
  if (message_get_args(m, nullptr, 's', &first, 0) && field(r.arg0, first)) r.has_arg = 1;
  if (invoke(c)) {
    for (unsigned i = 0; i < c.count; ++i) {
      if (Peer* target = peer(c.recipients[i])) target->send(m);
    }
  }
}

void Bus::change(const char* name, uint32_t before, uint32_t after) {
  if (before == after) return;
  Peer* old = peer(before);
  Peer* next = peer(after);
  const char* a = old ? old->unique : "";
  const char* b = next ? next->unique : "";
  Owned changed(message_new_signal(kPath, kDriver, "NameOwnerChanged"));
  if (changed.ptr && message_append_args(changed.ptr, 's', &name, 's', &a, 's', &b, 0)) {
    stamp(changed.ptr, nullptr);
    broadcast(0, kDriver, changed.ptr);
  }
  for (Peer* target : {old, next}) {
    if (!target || target->dead) continue;
    Owned event(message_new_signal(kPath, kDriver, target == old ? "NameLost" : "NameAcquired"));
    if (event.ptr && message_append_args(event.ptr, 's', &name, 0)) {
      stamp(event.ptr, target->unique);
      target->send(event.ptr);
    }
  }
}

void Bus::disconnect(Peer& p) {
  p.dead = true;
  if (p.id) {
    Call c{};
    c.op = Op::Disconnect;
    c.peer = p.id;
    while (invoke(c) && c.result) change(c.name, c.before, c.after);
    change(p.unique, p.id, 0);
  }
  close(p.fd);
  p = Peer{};
}

void Bus::error(Peer& p, Message* m, const char* reason) {
  if (message_get_type(m) != kMethod || message_get_no_reply(m)) return;
  Owned e(message_new(kError));
  if (!e.ptr) return;
  std::string name = "org.freedesktop.DBus.Error.";
  name += reason;
  stamp(e.ptr, p.id ? p.unique : nullptr);
  if (message_set_error_name(e.ptr, name.c_str()) &&
      message_set_reply_serial(e.ptr, message_get_serial(m)) &&
      message_append_args(e.ptr, 's', &reason, 0)) p.send(e.ptr);
}

bool Bus::dispatch(Peer& p, Message* m) {
  const int kind = message_get_type(m);
  const char* dest = message_get_destination(m);
  const char* iface = message_get_interface(m);
  const char* member = message_get_member(m);
  const bool driver = same(dest, kDriver);
  const bool hello = driver && kind == kMethod && same(member, "Hello") &&
                     same(message_get_path(m), kPath) && (!iface || same(iface, kDriver));
  if ((!p.id && !hello) || message_contains_unix_fds(m) || !message_get_serial(m))
    return false;
  if (trace && kind == kMethod)
    fprintf(stderr, "davebusd: %s %s -> %s %s\n", address.sun_path, p.unique,
            dest ? dest : "-", member);

  Call c{};
  c.peer = p.id;
  if (!driver && (dest || !same(iface, "org.freedesktop.DBus.Peer"))) {
    // Never trust the client-provided sender, including on replies.
    Owned copy(message_copy(m));
    if (!copy.ptr || !message_set_sender(copy.ptr, p.unique)) return false;
    message_set_serial(copy.ptr, message_get_serial(m));
    if (!dest && kind == kSignal) {
      broadcast(p.id, p.unique, copy.ptr);
    } else {
      c.op = Op::Lookup;
      if (!field(c.name, dest) || !invoke(c)) return false;
      if (Peer* target = peer(c.result)) target->send(copy.ptr);
      else error(p, m, "ServiceUnknown");
    }
    return true;
  }
  if (kind != kMethod) return true;
  Owned reply(message_new(kReturn));
  if (!reply.ptr) return false;
  Message* out = reply.ptr;
  const char* arg = nullptr;
  bool empty = message_has_signature(m, "");
  bool string_arg = message_has_signature(m, "s") &&
                    message_get_args(m, nullptr, 's', &arg, 0);
  const char* text = nullptr;
  const char* failure = nullptr;
  if (same(iface, "org.freedesktop.DBus.Peer") && empty) {
    if (same(member, "GetMachineId")) text = machine_id;
    else if (!same(member, "Ping")) failure = "UnknownMethod";
  } else if ((iface && !same(iface, kDriver)) || !same(message_get_path(m), kPath)) {
    failure = "UnknownMethod";
  } else if (hello && empty) {
    c.op = Op::Hello;
    if (p.id) failure = "Failed";
    else if (!invoke(c)) failure = "LimitsExceeded";
    else {
      p.id = c.peer;
      snprintf(p.unique, sizeof(p.unique), ":1.%u", p.id);
      text = p.unique;
    }
  } else if (same(member, "GetId") && empty) {
    text = guid;
  } else if (same(member, "ListActivatableNames") && empty) {
    // Chromium checks for activatable desktop services. We have none.
    const char** items = nullptr;
    if (!message_append_args(out, 'a', 's', &items, 0, 0)) return false;
  } else if (same(member, "ListNames") && empty) {
    const char* list[1 + broker::kPeers + broker::kNames];
    char names[broker::kNames][256];
    int n = 0;
    list[n++] = kDriver;
    for (auto& other : peers) if (other.id) list[n++] = other.unique;
    c.op = Op::Enumerate;
    for (unsigned i = 0; i < broker::kNames; ++i) {
      c.flags = i;
      if (!invoke(c)) return false;
      if (c.result) {
        field(names[i], c.name);
        list[n++] = names[i];
      }
    }
    const char** items = list;
    if (!message_append_args(out, 'a', 's', &items, n, 0)) return false;
  } else if (same(member, "AddMatch") || same(member, "RemoveMatch")) {
    c.op = same(member, "AddMatch") ? Op::Subscribe : Op::Unsubscribe;
    if (!string_arg || !parse_rule(arg, c.match)) failure = "MatchRuleInvalid";
    else if (!invoke(c)) failure = "LimitsExceeded";
    else if (c.op == Op::Unsubscribe && !c.result) failure = "MatchRuleNotFound";
  } else if (same(member, "RequestName") || same(member, "ReleaseName")) {
    bool request = same(member, "RequestName");
    c.op = request ? Op::Request : Op::Release;
    bool valid = request ? (message_has_signature(m, "su") &&
        message_get_args(m, nullptr, 's', &arg, 'u', &c.flags, 0)) : string_arg;
    if (!valid || !validate_bus_name(arg, nullptr) || *arg == ':' || c.flags > 7 ||
        same(arg, kDriver) || !field(c.name, arg)) failure = "InvalidArgs";
    else if (uid == kSystem && p.cred.uid != 0) failure = "AccessDenied";
    else if (!invoke(c)) failure = "LimitsExceeded";
    else if (!message_append_args(out, 'u', &c.result, 0)) return false;
  } else if (same(member, "NameHasOwner") || same(member, "GetNameOwner") ||
             same(member, "GetConnectionUnixUser") || same(member, "GetConnectionUnixProcessID")) {
    c.op = Op::Lookup;
    if (!string_arg || !validate_bus_name(arg, nullptr) || !field(c.name, arg)) {
      failure = "InvalidArgs";
    } else if (!invoke(c)) {
      failure = "Failed";
    } else {
      Peer* target = peer(c.result);
      uint32_t present = target || same(arg, kDriver);
      if (same(member, "NameHasOwner")) {
        if (!message_append_args(out, 'b', &present, 0)) return false;
      } else if (!present) failure = "NameHasNoOwner";
      else if (same(member, "GetNameOwner")) text = target ? target->unique : kDriver;
      else {
        uint32_t value = same(member, "GetConnectionUnixUser")
            ? (target ? target->cred.uid : geteuid()) : (target ? target->cred.pid : getpid());
        if (!message_append_args(out, 'u', &value, 0)) return false;
      }
    }
  } else {
    failure = "UnknownMethod";
  }
  if (failure) {
    error(p, m, failure);
    return true;
  }
  if (!message_get_no_reply(m)) {
    stamp(out, p.unique);
    if (!message_set_reply_serial(out, message_get_serial(m)) ||
        (text && !message_append_args(out, 's', &text, 0))) return false;
    p.send(out);
  }
  if (hello) change(p.unique, 0, p.id);
  else if (c.before != c.after) change(c.name, c.before, c.after);
  return true;
}
}  // namespace dbus
