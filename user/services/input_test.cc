// Guest half of tools/test_virtioinput_service.py. Not installed by default.
#include "nic_hw.h"
#include "kernel/dev/hid_text.h"
#include "kernel/dev/input_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

namespace {
using namespace daveos::service;

#define CHECK(x) do { if (!(x)) { \
  std::fprintf(stderr, "input_test:%d: %s (errno %d)\n", __LINE__, #x, errno); \
  _exit(1); \
} } while (0)

constexpr int kInputFd = 8;  // inherited from the shell, open across restart

DaveosInputEvent next(bool wait_poll = true) {
  pollfd p{kInputFd, POLLIN, 0};
  DaveosInputEvent e{};
  if (wait_poll) CHECK(poll(&p, 1, 1500) == 1 && p.revents == POLLIN);
  CHECK(read(kInputFd, &e, sizeof(e)) == sizeof(e) && e.time_ns != 0);
  return e;
}

void event(uint16_t type, uint16_t code, int value) {
  const auto e = next();
  CHECK(e.type == type && e.code == code && e.value == value);
}

void key(uint16_t code, int value) {
  event(DAVEOS_EV_KEY, code, value);
}

void exercise(bool tablet, int pid, bool usb) {
  std::puts("INPUT-TEST-PRESS");
  std::fflush(stdout);
  // IRQ order is unspecified between slots, but each queue stays ordered.
  bool x = false, y = false, button = false;
  const uint16_t codes[] = {DAVEOS_KEY_HID(225), DAVEOS_KEY_HID(4), 'A', 'A'};
  unsigned keys = 0;
  while (!x || !y || !button || keys < 4) {
    // After the physical press, the next character comes from the repeat
    // timer. Exercise a blocking read across that IRQ wait without poll.
    const auto e = next(keys != 3);
    std::printf("input: %u %u %d\n", e.type, e.code, e.value);
    std::fflush(stdout);
    if (e.type == DAVEOS_EV_KEY && e.code == DAVEOS_BTN_LEFT) {
      CHECK(e.value == 1);
      button = true;
    } else if (e.type == DAVEOS_EV_KEY) {
      CHECK(keys < 4 && e.code == codes[keys] && e.value == 1);
      ++keys;
    } else {
      CHECK(e.type == (tablet ? DAVEOS_EV_ABS : DAVEOS_EV_REL));
      if (e.code == 0) {
        CHECK(e.value == (tablet ? 12345 : 23));
        x = true;
      } else {
        CHECK(e.code == 1 && e.value == (tablet ? 23456 : -17));
        y = true;
      }
    }
  }
  if (usb) {
    // USB reports describe the whole keyboard. Leave just Shift held
    // so the first key-up report after restart is completely neutral.
    std::puts("INPUT-TEST-RELEASE-A");
    std::fflush(stdout);
    key(DAVEOS_KEY_HID(4), 0);
  }
  CHECK(kill(pid, SIGKILL) == 0);
  if (!usb) key(DAVEOS_KEY_HID(4), 0);
  key(DAVEOS_KEY_HID(225), 0);
  key(DAVEOS_BTN_LEFT, 0);
}

void usb_restarted(bool tablet) {
  // Release the QEMU holds and require fresh motion on the reclaimed
  // interface before testing the keyboard without the old modifier.
  std::puts("INPUT-TEST-USB-MOTION");
  std::fflush(stdout);
  event(tablet ? DAVEOS_EV_ABS : DAVEOS_EV_REL, 0, tablet ? 4321 : -13);
  event(tablet ? DAVEOS_EV_ABS : DAVEOS_EV_REL, 1, tablet ? 8765 : 19);
  std::puts("INPUT-TEST-USB-KEY");
  std::fflush(stdout);
  key(DAVEOS_KEY_HID(5), 1);
  key('b', 1);
  key(DAVEOS_KEY_HID(5), 0);
}

void restarted() {
  // Four synchronized batches wrap the 64-entry keyboard ring.
  // No modifier from the first generation survives.
  for (unsigned batch = 0; batch < 4; ++batch) {
    std::printf("INPUT-TEST-BATCH-%u\n", batch);
    std::fflush(stdout);
    for (unsigned i = 0; i < 10; ++i) {
      key(DAVEOS_KEY_HID(5), 1);
      key('b', 1);
      key(DAVEOS_KEY_HID(5), 0);
    }
  }
}

bool submit(int fd, uint16_t type, uint16_t code, int value) {
  DaveosServiceInput e{};
  e.type = type;
  e.code = code;
  e.value = value;
  return nic::ioctl_cmd(fd, DAVEOS_SERVICE_IOC_INPUT_EVENT, &e);
}

void mixed(int first, int second) {
  Endpoint a(make_endpoint(first)), b(make_endpoint(second));
  CHECK(a.ok() && b.ok());
  constexpr auto shared = DAVEOS_KEY_HID(4);
  constexpr auto solo = DAVEOS_KEY_HID(5);
  // A holds the key first; B holds the button first. Neither the first
  // nor the last press alone determines ownership at disconnect.
  CHECK(submit(a.fd(), DAVEOS_EV_KEY, shared, 1));
  CHECK(submit(b.fd(), DAVEOS_EV_KEY, DAVEOS_BTN_LEFT, 1));
  key(shared, 1);
  key(DAVEOS_BTN_LEFT, 1);

  // A producer cannot repeat a key held only by its peer. Once both
  // hold it, the second down must not become another physical press.
  CHECK(!submit(b.fd(), DAVEOS_EV_KEY, shared, 2) && errno == ENOTTY);
  CHECK(submit(b.fd(), DAVEOS_EV_KEY, shared, 1));
  CHECK(submit(a.fd(), DAVEOS_EV_KEY, shared, 2));
  CHECK(submit(a.fd(), DAVEOS_EV_KEY, DAVEOS_BTN_LEFT, 1));
  CHECK(submit(a.fd(), DAVEOS_EV_KEY, solo, 1));
  CHECK(submit(a.fd(), DAVEOS_EV_KEY, DAVEOS_BTN_RIGHT, 1));
  key(solo, 1);
  key(DAVEOS_BTN_RIGHT, 1);

  // Only A's exclusive holds should be released. B can still repeat
  // and deliver motion through the original event0 descriptor.
  CHECK(close(a.fd()) == 0);
  key(solo, 0);
  key(DAVEOS_BTN_RIGHT, 0);
  CHECK(submit(b.fd(), DAVEOS_EV_KEY, shared, 2));
  CHECK(submit(b.fd(), DAVEOS_EV_REL, DAVEOS_REL_X, -9));
  event(DAVEOS_EV_REL, DAVEOS_REL_X, -9);
  CHECK(close(b.fd()) == 0);
  key(shared, 0);
  key(DAVEOS_BTN_LEFT, 0);
  pollfd p{kInputFd, POLLIN, 0};
  CHECK(poll(&p, 1, 0) == 0);
}

void producers() {
  const int usb = daveos::service::bind(DAVEOS_SERVICE_CLASS_USB_HID);
  const int virtio = daveos::service::bind(DAVEOS_SERVICE_CLASS_VIRTIO_INPUT);
  CHECK(usb >= 0 && virtio >= 0);
  mixed(usb, virtio);
  mixed(virtio, usb);
  CHECK(close(usb) == 0);
  CHECK(close(virtio) == 0);
}

void grants() {
  auto text = [](uint8_t usage, uint8_t mods, const char* expected) {
    char bytes[12];
    const auto n = HidText::translate(usage, mods, bytes);
    CHECK(n == std::strlen(expected) && !std::memcmp(bytes, expected, n));
  };
  text(0x38, 2, "?");
  text(0x2a, 0, "\x7f");
  text(0x52, 0, "\x1b[A");
  text(0x45, 0, "\x1b[24~");
  text(0x06, 1, "\x03");
  text(0x06, 3, "\x1b[27;6;67~");
  text(0x3d, 4, "\x1b\x04");
  int binding = daveos::service::bind(DAVEOS_SERVICE_CLASS_VIRTIO_INPUT);
  CHECK(binding >= 0);
  int fd = make_endpoint(binding);
  CHECK(fd >= 0);
  DaveosServiceInput e{};
  e.type = DAVEOS_EV_KEY;
  e.code = DAVEOS_KEY_HID(4);
  e.value = 1;
  auto send = [&]() { return nic::ioctl_cmd(fd, DAVEOS_SERVICE_IOC_INPUT_EVENT, &e); };
  // DaveOS translates invalid ioctl arguments to ENOTTY.
  CHECK(!send() && errno == ENOTTY);
  Endpoint endpoint(fd);
  CHECK(endpoint.ok());
  e.text_len = sizeof(e.text) + 1;
  CHECK(!send() && errno == ENOTTY);
  e.text_len = 0;
  e.value = 2;
  CHECK(!send() && errno == ENOTTY);
  e.type = DAVEOS_EV_ABS;
  e.code = DAVEOS_ABS_X;
  e.value = 32768;
  CHECK(!send() && errno == ENOTTY);
  // Identification registers are readable; other slots are not granted.
  uint32_t id;
  CHECK(nic::rd32(fd, 0, 8, id) && id != 18);
  CHECK(!nic::rd32(fd, 0, 0x70, id) && errno == EPERM);
  int irq;
  CHECK(!nic::irq_attach(fd, 0, irq) && errno == EPERM);
  CHECK(close(binding) == 0);
  e.value = 1;
  CHECK(!send() && errno == EIO);
  CHECK(close(fd) == 0);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 3 && !std::strcmp(argv[1], "usb-restart")) {
    usb_restarted(!std::strcmp(argv[2], "tablet"));
  } else if (argc == 3 || (argc == 4 && !std::strcmp(argv[3], "usb"))) {
    const int pid = std::atoi(argv[2]);
    CHECK(pid > 1);
    exercise(!std::strcmp(argv[1], "tablet"), pid, argc == 4);
  } else if (argc == 2 && !std::strcmp(argv[1], "restart")) {
    restarted();
  } else if (argc == 2 && !std::strcmp(argv[1], "producers")) {
    producers();
  } else if (argc == 2 && !std::strcmp(argv[1], "grants")) {
    grants();
  } else {
    return 2;
  }
  return 0;
}
