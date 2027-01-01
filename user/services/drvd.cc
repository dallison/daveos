/*
 * Driver supervisor:
 *   drvd [--transport=subspace|pipe] <class> <program> [args...]
 *
 * Reserves the class's device node, then runs the driver with a fresh
 * endpoint and restarts it when it exits. Closing the binding, including by
 * being killed, removes the device and revokes the driver's endpoint.
 */
#include "driver_identity.h"
#include "service_admin.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>

namespace {

namespace service = daveos::service;

/* Safety USB counts every restart until an explicit subsystem start.
 * Other drivers get a fresh budget after a stable run. */
constexpr int kMaxRestarts = 5;
constexpr time_t kStableSeconds = 10;

volatile sig_atomic_t g_stop;
volatile pid_t g_child;

/* The handler also ends the driver, so a signal that arrives just before
 * waitpid() still makes it return. */
void on_term(int) {
  g_stop = 1;
  if (g_child > 0) {
    kill(g_child, SIGTERM);
  }
}

time_t now_seconds() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

void name_supervisor(const char* program, unsigned instance) {
  const char* slash = strrchr(program, '/');
  const char* name = slash ? slash + 1 : program;
  // comm is 15 bytes. Keep the supervisor distinct from the child so
  // pidof still finds only the driver, including during a restart.
  if (strcmp(name, "virtioinputd") == 0) name = "inputd";
  if (strcmp(name, "usbstoraged") == 0) name = "usbstord";
  char label[16];
  if (instance) {
    if (strcmp(name, "virtionetd") == 0) name = "virtnetd";
    snprintf(label, sizeof(label), "drvd:%.8s:%u", name, instance);
  } else {
    snprintf(label, sizeof(label), "drvd:%.10s", name);
  }
  if (prctl(PR_SET_NAME, label, 0L, 0L, 0L) < 0) perror("drvd: PR_SET_NAME");
}

[[noreturn]] void run_driver(uint32_t cls, int endpoint, char** argv) {
  sigset_t none;
  sigemptyset(&none);
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  sigprocmask(SIG_SETMASK, &none, nullptr);
  // Keep the supervisor's copy for retries if a driver dies before startup.
  // The inherited pipe can occupy the driver's reserved endpoint slot.
  int ready = adastra_notify_fd();
  if (ready == service::kEndpointFd) {
    ready = fcntl(ready, F_DUPFD, service::kEndpointFd + 1);
    if (ready < 0) _exit(126);
  }
  if (endpoint == service::kEndpointFd) {
    fcntl(endpoint, F_SETFD, 0);
  } else if (dup2(endpoint, service::kEndpointFd) < 0) {
    _exit(126);
  }
  /* The binding and the original endpoint are close-on-exec. */
  if (!service::drop_driver_privileges(cls)) {
    fprintf(stderr, "drvd: cannot drop privileges for %s\n", argv[0]);
    _exit(126);
  }
  /* The driver reports its own readiness; see notify_ready(). */
  char notify[48];
  char* envp[] = {nullptr, nullptr};
  if (ready >= 0) {
    snprintf(notify, sizeof(notify), "%s=%d", ADASTRA_NOTIFY_ENV, ready);
    envp[0] = notify;
  }
  execve(argv[0], argv, envp);
  _exit(127);
}

}  // namespace

int main(int argc, char** argv) {
  uint32_t transport = DAVEOS_SERVICE_TRANSPORT_DEFAULT;
  uint32_t cls = 0;
  unsigned instance = 0;
  bool usage = false;
  if (argc > 1 && strncmp(argv[1], "--transport=", 12) == 0) {
    const char* name = argv[1] + 12;
    if (strcmp(name, "subspace") == 0) {
      transport = DAVEOS_SERVICE_TRANSPORT_SUBSPACE;
    } else if (strcmp(name, "pipe") == 0) {
      transport = DAVEOS_SERVICE_TRANSPORT_PIPE;
    } else {
      usage = true;
    }
    argc--;
    argv++;
  }
  if (argc > 1 && strcmp(argv[1], "gpio") == 0) {
    cls = DAVEOS_SERVICE_CLASS_GPIO;
  } else if (argc > 1 && strcmp(argv[1], "bench") == 0) {
    cls = DAVEOS_SERVICE_CLASS_BENCH;
  } else if (argc > 1 && strcmp(argv[1], "net") == 0) {
    cls = DAVEOS_SERVICE_CLASS_NET;
  } else if (argc > 1 && strcmp(argv[1], "netnic") == 0) {
    cls = DAVEOS_SERVICE_CLASS_NETNIC;
  } else if (argc > 1 && strncmp(argv[1], "netnic:", 7) == 0) {
    const char* ordinal = argv[1] + 7;
    static_assert(DAVEOS_NETNIC_MAX <= 10);
    if (ordinal[0] >= '0' && ordinal[0] < '0' + DAVEOS_NETNIC_MAX && !ordinal[1]) {
      instance = ordinal[0] - '0';
      cls = DAVEOS_NETNIC_BIND(instance);
    }
  } else if (argc > 1 && strcmp(argv[1], "fs") == 0) {
    cls = DAVEOS_SERVICE_CLASS_FS;
  } else if (argc > 1 && strcmp(argv[1], "ext4") == 0) {
    cls = DAVEOS_SERVICE_CLASS_EXT4;
  } else if (argc > 1 && strcmp(argv[1], "ramfb") == 0) {
    cls = DAVEOS_SERVICE_CLASS_RAMFB;
  } else if (argc > 1 && strcmp(argv[1], "usb-xhci") == 0) {
    cls = DAVEOS_SERVICE_CLASS_USB_XHCI;
  } else if (argc > 1 && strcmp(argv[1], "usb-bus") == 0) {
    cls = DAVEOS_SERVICE_CLASS_USB_BUS;
  } else if (argc > 1 && strcmp(argv[1], "usb-hid") == 0) {
    cls = DAVEOS_SERVICE_CLASS_USB_HID;
  } else if (argc > 1 && strcmp(argv[1], "usb-storage") == 0) {
    cls = DAVEOS_SERVICE_CLASS_USB_STORAGE;
  } else if (argc > 1 && strcmp(argv[1], "loop") == 0) {
    cls = DAVEOS_SERVICE_CLASS_LOOP;
  } else if (argc > 1 && strcmp(argv[1], "virtio-snd") == 0) {
    cls = DAVEOS_SERVICE_CLASS_VIRTIO_SND;
  } else if (argc > 1 && strcmp(argv[1], "virtio-input") == 0) {
    cls = DAVEOS_SERVICE_CLASS_VIRTIO_INPUT;
  }
  if (usage || cls == 0 || argc < 3) {
    fprintf(stderr, "usage: drvd [--transport=subspace|pipe] "
                    "gpio|bench|net|netnic[:N]|fs|ext4|ramfb|usb-xhci|usb-bus|"
                    "usb-hid|usb-storage|loop|virtio-snd|virtio-input <program> [args...]\n");
    return 2;
  }
  int binding = service::bind(cls, transport);
  if (binding < 0) {
    fprintf(stderr, "drvd: bind %s: %s\n", argv[1], strerror(errno));
    return 1;
  }
  name_supervisor(argv[2], instance);

  struct sigaction sa{};
  sa.sa_handler = on_term;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigset_t term;
  sigset_t old;
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  sigaddset(&term, SIGINT);

  const bool safety_usb = DAVEOS_CONFIG_SAFETY &&
      (cls == DAVEOS_SERVICE_CLASS_USB_XHCI || cls == DAVEOS_SERVICE_CLASS_USB_BUS ||
       cls == DAVEOS_SERVICE_CLASS_USB_HID || cls == DAVEOS_SERVICE_CLASS_USB_STORAGE);
  int restarts = 0;
  while (g_stop == 0) {
    int endpoint = service::make_endpoint(binding);
    if (endpoint < 0) {
      fprintf(stderr, "drvd: endpoint: %s\n", strerror(errno));
      return 1;
    }
    const time_t started = now_seconds();
    /* Hold signals until the handler can see the child. */
    sigprocmask(SIG_BLOCK, &term, &old);
    pid_t child = g_stop != 0 ? -1 : fork();
    if (child == 0) {
      run_driver(cls, endpoint, argv + 2);
    }
    g_child = child;
    sigprocmask(SIG_SETMASK, &old, nullptr);
    /* Only the driver may keep the endpoint: its exit is the final close. */
    close(endpoint);
    if (child < 0) {
      break;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    g_child = 0;
    if (g_stop != 0) {
      break;
    }
    if (!safety_usb && now_seconds() - started >= kStableSeconds) {
      restarts = 0;
    }
    fprintf(stderr, "drvd: %s ended, status 0x%x\n", argv[2], status);
    if (restarts == kMaxRestarts) {
      if (safety_usb) {
        fprintf(stderr, "drvd: %s exhausted %d USB recovery attempts; "
                        "stop and start the usb subsystem\n", argv[2], restarts);
      } else {
        fprintf(stderr, "drvd: %s keeps failing, giving up\n", argv[2]);
      }
      return 1;
    }
    ++restarts;
    usleep(static_cast<useconds_t>(10000) << restarts);
  }
  return 0;
}
