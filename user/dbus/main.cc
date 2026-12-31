#include "adastra_notify.h"
#include "bus.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace dbus {
bool trace = false;
char machine_id[33];

namespace {
volatile sig_atomic_t stopping = 0;
void stop_handler(int) { stopping = 1; }

int64_t now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

bool random_id(char* id) {
  unsigned char bytes[16];
  if (getrandom(bytes, sizeof(bytes), 0) != sizeof(bytes)) return false;
  for (unsigned i = 0; i < sizeof(bytes); ++i)
    snprintf(id + 2 * i, 3, "%02x", static_cast<unsigned>(bytes[i]));
  return true;
}

bool machine_identity() {
  const char* path = "/etc/machine-id";
  int fd = open(path, O_RDONLY | O_NOFOLLOW);
  if (fd >= 0) {
    ssize_t n = read(fd, machine_id, 32);
    close(fd);
    return n == 32 && strspn(machine_id, "0123456789abcdef") == 32;
  }
  if (errno != ENOENT || !random_id(machine_id)) return false;
  const char* temp = "/etc/.machine-id.tmp";
  unlink(temp);
  fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0444);
  if (fd < 0) return false;
  bool ok = write(fd, machine_id, 32) == 32 && write(fd, "\n", 1) == 1;
  close(fd);
  if (ok && rename(temp, path) == 0) return true;
  unlink(temp);
  return false;
}

// An abstract socket disappears on process death. Hold it while replacing
// stale pathname sockets, so a second instance can't unlink a live bus.
int acquire_instance() {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  constexpr char name[] = "davebusd";
  memcpy(addr.sun_path + 1, name, sizeof(name) - 1);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr),
           offsetof(sockaddr_un, sun_path) + sizeof(name)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

bool directory(const char* path, mode_t mode) {
  if (mkdir(path, mode) == 0) return true;
  struct stat st{};
  return errno == EEXIST && lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
         st.st_uid == 0 && !(st.st_mode & 0022);
}
}  // namespace

bool Bus::start(uint32_t user) {
  uid = user;
  if (!random_id(guid)) return false;
  device = open(broker::kDevice, O_RDWR | O_CLOEXEC);
  if (device < 0) return false;
  address.sun_family = AF_UNIX;
  if (uid == kSystem) {
    snprintf(address.sun_path, sizeof(address.sun_path), "/run/dbus/system_bus_socket");
  } else {
    char dir[64];
    snprintf(dir, sizeof(dir), "/run/user/%u", uid);
    if (!directory(dir, 0755)) return false;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/bus", dir);
  }
  listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
  if (listener < 0) return false;
  unlink(address.sun_path);
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
      listen(listener, 16)) return false;
  // Session authorization uses the immutable connection credentials below.
  chmod(address.sun_path, 0666);
  fprintf(stderr, "davebusd: listening on %s\n", address.sun_path);
  return true;
}

void Bus::stop() {
  if (listener >= 0) {
    close(listener);
    unlink(address.sun_path);
  }
  for (auto& p : peers) if (p.fd >= 0) close(p.fd);
  if (device >= 0) close(device);
}

void Bus::accept_peer() {
  int fd = accept(listener, nullptr, nullptr);
  if (fd < 0) return;
  ucred cred{};
  socklen_t length = sizeof(cred);
  if (!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) &&
      length == sizeof(cred) && cred.pid && (uid == kSystem || uid == cred.uid) &&
      fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
    for (auto& p : peers) {
      if (p.fd >= 0) continue;
      p.fd = fd;
      p.cred = cred;
      p.deadline = now() + 10;
      return;
    }
  }
  close(fd);
}

bool Bus::authenticate(Peer& p, const std::string& line) {
  using Phase = Peer::Phase;
  auto answer = [&](const char* s) { p.queue(s, strlen(s)); };
  if (line == "CANCEL" || line == "AUTH") {
    p.phase = Phase::Auth;
    answer("REJECTED EXTERNAL\r\n");
  } else if (p.phase == Phase::Begin) {
    if (line == "BEGIN") p.phase = Phase::Messages;
    else {
      if (trace) fprintf(stderr, "davebusd: auth %s: %s\n", address.sun_path,
                         line == "NEGOTIATE_UNIX_FD" ? "NEGOTIATE_UNIX_FD" : "unknown");
      answer("ERROR Unix FD passing not supported\r\n");
    }
  } else if (p.phase == Phase::Auth && line == "AUTH EXTERNAL") {
    p.phase = Phase::Data;
    answer("DATA\r\n");
  } else if ((p.phase == Phase::Auth && line.find("AUTH EXTERNAL ") == 0) ||
             (p.phase == Phase::Data && (line == "DATA" || line.find("DATA ") == 0))) {
    std::string hex = p.phase == Phase::Auth ? line.substr(14) :
                      line == "DATA" ? "" : line.substr(5);
    char decimal[16], expected[32];
    int n = snprintf(decimal, sizeof(decimal), "%u", p.cred.uid);
    for (int i = 0; i < n; ++i) snprintf(expected + i * 2, 3, "%02x", decimal[i]);
    if (!hex.empty() && hex != expected) {
      p.phase = Phase::Auth;
      answer("REJECTED EXTERNAL\r\n");
    } else {
      p.phase = Phase::Begin;
      answer("OK ");
      answer(guid);
      answer("\r\n");
    }
  } else {
    p.phase = Phase::Auth;
    answer("REJECTED EXTERNAL\r\n");
  }
  return !p.dead;
}

bool Bus::read_input(Peer& p) {
  char data[8192];
  ssize_t n = read(p.fd, data, sizeof(data));
  if (n < 0) return errno == EAGAIN || errno == EINTR;
  if (!n) return false;
  p.input.append(data, n);
  using Phase = Peer::Phase;
  while (!p.input.empty()) {
    if (p.phase == Phase::Initial) {
      if (p.input[0] != 0) return false;
      p.input.erase(0, 1);
      p.phase = Phase::Auth;
    } else if (p.phase != Phase::Messages) {
      size_t end = p.input.find("\r\n");
      if (end == std::string::npos) return p.input.size() <= 1024;
      if (end > 1024 || !authenticate(p, p.input.substr(0, end))) return false;
      p.input.erase(0, end + 2);
    } else {
      if (p.input.size() < 16) break;
      int size = wire::message_demarshal_bytes_needed(p.input.data(), p.input.size());
      if (size < 16 || static_cast<size_t>(size) > kMaxMessage) return false;
      if (p.input.size() < static_cast<size_t>(size)) break;
      wire::Owned m(wire::message_demarshal(p.input.data(), size, nullptr));
      if (!m.ptr || !dispatch(p, m.ptr)) return false;
      p.input.erase(0, size);
    }
  }
  return !p.dead;
}

void Bus::service(Peer& p, short events) {
  if (events & (POLLERR | POLLNVAL)) p.dead = true;
  if (!p.dead && (events & (POLLIN | POLLHUP)) && !read_input(p)) p.dead = true;
  if (!p.dead && !p.output.empty() && (events & (POLLIN | POLLOUT))) {
    ssize_t n = write(p.fd, p.output.data(), p.output.size());
    if (n > 0) p.output.erase(0, n);
    else if (!n || (errno != EAGAIN && errno != EINTR)) p.dead = true;
  }
  if (p.dead || (!p.id && now() >= p.deadline)) disconnect(p);
}

// The standard image has root and one desktop account. Bound the number
// of domains independently from the per-bus connection and queue limits.
constexpr unsigned kDomains = 8;
static Bus buses[kDomains];

int run() {
  if (!wire::load() || !machine_identity() || !directory("/run/dbus", 0755) ||
      !directory("/run/user", 0755)) return 1;
  unsigned count = 0;
  if (!buses[count++].start(kSystem) || !buses[count++].start(0)) return 1;
  setpwent();
  while (passwd* pw = getpwent()) {
    if (pw->pw_uid < 1000 || pw->pw_uid >= 65534) continue;
    bool exists = false;
    for (unsigned i = 0; i < count; ++i) if (buses[i].uid == pw->pw_uid) exists = true;
    if (exists) continue;
    if (count == kDomains || !buses[count++].start(pw->pw_uid)) return 1;
  }
  endpwent();
  if (!stopping) adastra_notify_ready();
  while (!stopping) {
    pollfd fds[kDomains * (1 + broker::kPeers)];
    unsigned n = 0;
    for (unsigned i = 0; i < count; ++i) {
      fds[n++] = {buses[i].listener, POLLIN, 0};
      for (auto& p : buses[i].peers) {
        if (p.fd < 0) continue;
        short events = POLLIN;
        if (!p.output.empty()) events |= POLLOUT;
        fds[n++] = {p.fd, events, 0};
      }
    }
    if (poll(fds, n, 500) < 0) {
      if (errno == EINTR) continue;
      return 1;
    }
    n = 0;
    for (unsigned i = 0; i < count; ++i) {
      Bus& b = buses[i];
      short events = fds[n++].revents;
      for (auto& p : b.peers) if (p.fd >= 0) b.service(p, fds[n++].revents);
      if (events & POLLIN) b.accept_peer();
    }
  }
  return 0;
}
}  // namespace dbus

int main(int argc, char** argv) {
  using namespace dbus;
  trace = argc == 2 && strcmp(argv[1], "--trace") == 0;
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, stop_handler);
  signal(SIGINT, stop_handler);
  int lock = acquire_instance();
  if (lock < 0) {
    perror("davebusd: acquire instance");
    return 1;
  }
  int rc = run();
  if (rc) perror("davebusd");
  for (auto& b : buses) b.stop();
  close(lock);
  return rc;
}
