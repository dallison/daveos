#pragma once

#include "dbus_abi.h"
#include "wire.h"

#include <string>
#include <sys/socket.h>
#include <sys/un.h>

namespace dbus {
constexpr size_t kMaxMessage = 1024 * 1024;
constexpr uint32_t kSystem = UINT32_MAX;
extern bool trace;
extern char machine_id[33];

struct Peer {
  enum class Phase { Initial, Auth, Data, Begin, Messages };
  int fd = -1;
  ucred cred{};
  Phase phase = Phase::Initial;
  uint32_t id = 0;
  char unique[24]{};
  bool dead = false;
  int64_t deadline = 0;
  std::string input, output;
  void queue(const char* data, size_t size);
  void send(wire::Message* m);
};

struct Bus {
  uint32_t uid = kSystem;
  int listener = -1, device = -1;
  char guid[33]{};
  sockaddr_un address{};
  Peer peers[broker::kPeers];
  uint32_t serial = 0;

  bool start(uint32_t user);
  void stop();
  void accept_peer();
  void service(Peer& p, short events);
  void disconnect(Peer& p);

 private:
  bool read_input(Peer& p);
  bool authenticate(Peer& p, const std::string& line);
  bool dispatch(Peer& p, wire::Message* m);
  bool invoke(broker::Call& c);
  Peer* peer(uint32_t id);
  void stamp(wire::Message* m, const char* destination);
  void change(const char* name, uint32_t before, uint32_t after);
  void broadcast(uint32_t sender, const char* from, wire::Message* m);
  void error(Peer& p, wire::Message* m, const char* reason);
};
}  // namespace dbus
