// Guest smoke test and reference-daemon monitor. Only the runtime DSO is needed.
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

struct DBusConnection;
struct DBusMessage;
struct DBusError;
using C = DBusConnection;
using M = DBusMessage;
using Bool = uint32_t;

// Public libdbus ABI. Keep all objects opaque, including the optional error.
#define DBUS_API(X)                                                            \
  X(C*, connection_open_private, (const char*, DBusError*))                    \
  X(void, connection_set_exit_on_disconnect, (C*, Bool))                       \
  X(void, connection_close, (C*))                                              \
  X(void, connection_unref, (C*))                                              \
  X(Bool, connection_send, (C*, M*, uint32_t*))                                \
  X(M*, connection_send_with_reply_and_block, (C*, M*, int, DBusError*))       \
  X(void, connection_flush, (C*))                                              \
  X(Bool, connection_read_write, (C*, int))                                    \
  X(M*, connection_pop_message, (C*))                                          \
  X(Bool, bus_register, (C*, DBusError*))                                      \
  X(const char*, bus_get_unique_name, (C*))                                    \
  X(int, bus_request_name, (C*, const char*, unsigned, DBusError*))            \
  X(int, bus_release_name, (C*, const char*, DBusError*))                      \
  X(M*, message_new_method_call, (const char*, const char*, const char*, const char*)) \
  X(M*, message_new_method_return, (M*))                                       \
  X(M*, message_new_signal, (const char*, const char*, const char*))           \
  X(Bool, message_append_args, (M*, int, ...))                                 \
  X(Bool, message_get_args, (M*, DBusError*, int, ...))                        \
  X(int, message_get_type, (M*))                                               \
  X(uint32_t, message_get_reply_serial, (M*))                                  \
  X(const char*, message_get_sender, (M*))                                     \
  X(const char*, message_get_destination, (M*))                                \
  X(const char*, message_get_interface, (M*))                                  \
  X(const char*, message_get_path, (M*))                                       \
  X(const char*, message_get_member, (M*))                                     \
  X(void, message_unref, (M*))

#define DECLARE(ret, name, args) ret (*name) args;
DBUS_API(DECLARE)
#undef DECLARE

bool load(void* lib) {
#define RESOLVE(ret, name, args)                                               \
  name = reinterpret_cast<decltype(name)>(dlsym(lib, "dbus_" #name));          \
  if (!name) {                                                                \
    puts("dbus_probe: missing dbus_" #name);                                  \
    return false;                                                             \
  }
  DBUS_API(RESOLVE)
#undef RESOLVE
  return true;
}

constexpr int kCall = 1, kReturn = 2, kSignal = 4;
constexpr unsigned kDoNotQueue = 4;
constexpr int kPrimaryOwner = 1, kExists = 3, kReleased = 1;
constexpr char kName[] = "org.daveos.Probe";
constexpr char kPath[] = "/org/daveos/Probe";
constexpr char kRule[] = "type='signal',interface='org.daveos.Probe',member='Changed'";
constexpr char kOwnerRule[] =
    "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
    "member='NameOwnerChanged',path='/org/freedesktop/DBus',arg0='org.daveos.Probe'";

struct Connection {
  C* ptr = nullptr;
  Connection() = default;
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection() { close(); }

  bool open(const char* address) {
    ptr = connection_open_private(address, nullptr);
    if (ptr) {
      connection_set_exit_on_disconnect(ptr, false);
      if (bus_register(ptr, nullptr)) return true;
    }
    printf("dbus_probe: connect/Hello failed: %s\n", address);
    return false;
  }

  void close() {
    if (!ptr) return;
    connection_close(ptr);
    connection_unref(ptr);
    ptr = nullptr;
  }
};

struct Message {
  M* ptr;
  explicit Message(M* m) : ptr(m) {}
  Message(const Message&) = delete;
  Message& operator=(const Message&) = delete;
  ~Message() { if (ptr) message_unref(ptr); }
};

// Wait for the daemon's acknowledgement before sending traffic on another socket.
bool match(C* c, const char* method, const char* rule) {
  Message call(message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                       "org.freedesktop.DBus", method));
  if (!call.ptr || !message_append_args(call.ptr, 's', &rule, 0)) return false;
  Message reply(connection_send_with_reply_and_block(c, call.ptr, 1500, nullptr));
  if (reply.ptr && message_get_type(reply.ptr) == kReturn) return true;
  printf("dbus_probe: %s failed: %s\n", method, rule);
  return false;
}

bool send(C* c, M* raw, const char* text, uint32_t* serial = nullptr) {
  Message m(raw);
  if (!raw || !message_append_args(raw, 's', &text, 0) ||
      !connection_send(c, raw, serial)) return false;
  connection_flush(c);
  return true;
}

const char* first_string(M* m) {
  const char* text = nullptr;
  return message_get_args(m, nullptr, 's', &text, 0) ? text : nullptr;
}

bool equal(const char* a, const char* b) {
  return a && b && strcmp(a, b) == 0;
}

// Ignore incidental bus notifications (e.g. NameAcquired). The reply also
// serves as an ordering barrier for the signal sent after RemoveMatch.
M* receive(C* c, C* from, int type, const char* text, uint32_t serial = 0) {
  for (int i = 0; i < 100; ++i) {
    M* m = connection_pop_message(c);
    if (!m) {
      if (!connection_read_write(c, 15)) break;
      continue;
    }
    bool probe = equal(message_get_interface(m), kName) && equal(message_get_path(m), kPath);
    if (probe && type == kReturn && message_get_type(m) == kSignal) {
      puts("dbus_probe: signal received after RemoveMatch");
      message_unref(m);
      return nullptr;
    }
    bool wanted = type == kReturn ? message_get_reply_serial(m) == serial
        : probe && equal(message_get_member(m), type == kCall ? "Echo" : "Changed");
    if (wanted && message_get_type(m) == type &&
        equal(message_get_sender(m), bus_get_unique_name(from)) && equal(first_string(m), text))
      return m;
    message_unref(m);
  }
  printf("dbus_probe: missing message type=%d arg0=%s\n", type, text);
  return nullptr;
}

bool exchange(C* service, C* client) {
  if (!match(client, "AddMatch", kRule) ||
      !send(service, message_new_signal(kPath, kName, "Changed"), "matched")) return false;
  Message signal(receive(client, service, kSignal, "matched"));
  if (!signal.ptr || !match(client, "RemoveMatch", kRule)) return false;

  uint32_t serial = 0;
  if (!send(client, message_new_method_call(kName, kPath, kName, "Echo"), "ping", &serial))
    return false;
  Message call(receive(service, client, kCall, "ping"));
  if (!call.ptr || !send(service, message_new_signal(kPath, kName, "Changed"), "removed") ||
      !send(service, message_new_method_return(call.ptr), "pong")) return false;
  Message reply(receive(client, service, kReturn, "pong", serial));
  return reply.ptr != nullptr;
}

int request(C* c) {
  return bus_request_name(c, kName, kDoNotQueue, nullptr);
}

bool owner_changed(C* observer, const char* before, const char* after) {
  for (int i = 0; i < 100; ++i) {
    Message m(connection_pop_message(observer));
    if (!m.ptr) {
      if (!connection_read_write(observer, 15)) break;
      continue;
    }
    if (!equal(message_get_member(m.ptr), "NameOwnerChanged")) continue;
    const char *name = nullptr, *old_owner = nullptr, *new_owner = nullptr;
    return message_get_type(m.ptr) == kSignal &&
           equal(message_get_sender(m.ptr), "org.freedesktop.DBus") &&
           message_get_args(m.ptr, nullptr, 's', &name, 's', &old_owner, 's', &new_owner, 0) &&
           equal(name, kName) && equal(old_owner, before) && equal(new_owner, after);
  }
  puts("dbus_probe: missing NameOwnerChanged");
  return false;
}

bool test() {
  Connection service, client, system;
  if (!service.open("unix:path=/run/user/0/bus") ||
      !client.open("unix:path=/run/user/0/bus") ||
      !system.open("unix:path=/run/dbus/system_bus_socket")) return false;
  if (!match(client.ptr, "AddMatch", kOwnerRule) ||
      request(service.ptr) != kPrimaryOwner || request(client.ptr) != kExists ||
      request(system.ptr) != kPrimaryOwner) {
    puts("dbus_probe: name ownership/isolation failed");
    return false;
  }
  const char* owner = bus_get_unique_name(service.ptr);
  if (!owner_changed(client.ptr, "", owner)) return false;
  puts("dbus_probe: isolated session and system names ok");
  if (!exchange(service.ptr, client.ptr)) return false;
  puts("dbus_probe: signal match/removal and call/reply ok");
  if (bus_release_name(service.ptr, kName, nullptr) != kReleased ||
      !owner_changed(client.ptr, owner, "") || !match(client.ptr, "RemoveMatch", kOwnerRule) ||
      request(client.ptr) != kPrimaryOwner) return false;

  // Close without ReleaseName. The daemon may service the other socket first.
  client.close();
  for (int i = 0; i < 50; ++i) {
    int result = request(service.ptr);
    if (result == kPrimaryOwner)
      return bus_release_name(service.ptr, kName, nullptr) == kReleased &&
             bus_release_name(system.ptr, kName, nullptr) == kReleased;
    if (result != kExists) break;
    usleep(10000);
  }
  puts("dbus_probe: name not reclaimed after disconnect");
  return false;
}

const char* field(const char* s) { return s ? s : "-"; }

// Exercise the adapter's stream boundary separately from libdbus, which
// would never send an invalid credential or malformed header.
bool check_auth() {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, "/run/user/0/bus");
  if (fd < 0) return false;
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
    close(fd);
    return false;
  }
  auto exchange_line = [&](const char* request, const char* expect) {
    char line[128]{};
    size_t len = strlen(request);
    if (write(fd, request, len) != static_cast<ssize_t>(len)) return false;
    for (size_t i = 0; i + 1 < sizeof(line); ++i) {
      if (read(fd, line + i, 1) != 1) return false;
      if (line[i] == '\n') return strncmp(line, expect, strlen(expect)) == 0;
    }
    return false;
  };
  char malformed[16]{};
  bool ok = write(fd, "\0AUTH EX", 8) == 8 &&
            exchange_line("TERNAL 31\r\n", "REJECTED EXTERNAL") &&
            exchange_line("AUTH EXTERNAL 30\r\n", "OK ") &&
            exchange_line("NEGOTIATE_UNIX_FD\r\n", "ERROR") &&
            write(fd, "BEGIN\r\n", 7) == 7 &&
            write(fd, malformed, sizeof(malformed)) == sizeof(malformed);
  pollfd event{fd, POLLIN, 0};
  ok = ok && poll(&event, 1, 1000) == 1 && read(fd, malformed, 1) == 0;
  close(fd);
  if (!ok || seteuid(1000)) return false;
  fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    ok = false;
  } else if (!connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
    event.fd = fd;
    ok = poll(&event, 1, 1000) == 1 && read(fd, malformed, 1) == 0;
  }
  if (fd >= 0) close(fd);
  int control = open("/dev/dbusbroker", O_RDWR);
  if (control >= 0) close(control);
  return seteuid(0) == 0 && control < 0 && ok;
}

bool slow_reader() {
  Connection idle, sender;
  if (!idle.open("unix:path=/run/user/0/bus") ||
      !sender.open("unix:path=/run/user/0/bus") ||
      request(idle.ptr) != kPrimaryOwner ||
      bus_request_name(sender.ptr, kName, 0, nullptr) != 2 ||
      !match(idle.ptr, "AddMatch", kRule)) return false;
  // More than the 2 MiB per-client limit. No read from idle after AddMatch.
  static char payload[32768];
  memset(payload, 'x', sizeof(payload) - 1);
  for (int i = 0; i < 80; ++i)
    if (!send(sender.ptr, message_new_signal(kPath, kName, "Changed"), payload)) return false;
  // A round trip on the same stream is a barrier. The queued owner should
  // have been promoted when the blocked subscriber was disconnected.
  return request(sender.ptr) == 4 && bus_release_name(sender.ptr, kName, nullptr) == kReleased;
}

bool edge_tests() {
  if (!check_auth()) {
    puts("dbus_probe: authentication or malformed frame test failed");
    return false;
  }
  puts("dbus_probe: EXTERNAL, session credentials, broker permissions and malformed frames ok");
  if (!slow_reader()) {
    puts("dbus_probe: slow reader or ownership transfer failed");
    return false;
  }
  puts("dbus_probe: slow reader eviction and queued ownership transfer ok");
  return true;
}

bool monitor(const char* address) {
  Connection bus;
  if (!bus.open(address) ||
      !match(bus.ptr, "AddMatch", "type='method_call',eavesdrop='true'")) return false;
  alarm(0);
  puts("dbus_probe: monitor ready");
  for (;;) {
    Message m(connection_pop_message(bus.ptr));
    if (!m.ptr) {
      if (!connection_read_write(bus.ptr, 1000)) return false;
      continue;
    }
    if (message_get_type(m.ptr) != kCall) continue;
    printf("call %s -> %s %s %s.%s arg0=%s\n", field(message_get_sender(m.ptr)),
           field(message_get_destination(m.ptr)), field(message_get_path(m.ptr)),
           field(message_get_interface(m.ptr)), field(message_get_member(m.ptr)),
           field(first_string(m.ptr)));
  }
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  bool watch = argc == 3 && (equal(argv[1], "--monitor") || equal(argv[1], "monitor"));
  bool edge = argc == 2 && equal(argv[1], "--edge");
  if (argc != 1 && !watch && !edge) {
    puts("usage: dbus_probe [--monitor ADDRESS | --edge]");
    return 2;
  }
  // Also bound stock libdbus's synchronous Hello, name operations and flushes.
  alarm(8);
  void* lib = dlopen("libdbus-1.so.3", RTLD_NOW);
  if (!lib) {
    printf("dbus_probe: dlopen libdbus-1.so.3: %s\n", field(dlerror()));
    return 1;
  }
  bool ok = load(lib) && (watch ? monitor(argv[2]) : edge ? edge_tests() : test());
  dlclose(lib);
  puts(ok ? "dbus_probe: PASS" : "dbus_probe: FAIL");
  return ok ? 0 : 1;
}
