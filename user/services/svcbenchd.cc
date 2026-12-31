/*
 * Driver for /dev/svcbench: svcbenchd echo|null [batch]
 *
 *   echo  each open file reads back what it last wrote
 *   null  accepts and returns data without looking at it, as a driver whose
 *         device transfers straight to and from the message buffer would
 */
#include "service.h"

#include <stdlib.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Request;

struct Store {
  uint64_t object_id;
  uint32_t size;
  uint8_t data[DAVEOS_SVCBENCH_MAX];
};
Store g_stores[8];

/* |object_id| 0 finds a free one. */
Store* find(uint64_t object_id) {
  for (Store& s : g_stores) {
    if (s.object_id == object_id) {
      return &s;
    }
  }
  return nullptr;
}

void handle(Endpoint& ep, const Request& req, bool echo) {
  Store* s = echo ? find(req.object_id()) : nullptr;
  switch (req.body_case()) {
    case Request::kWriteFieldNumber: {
      const uint32_t n = req.payload_size();
      if (echo) {
        if (s == nullptr) {
          s = find(0);
        }
        if (s == nullptr) {
          ep.reply(req, -ENOSPC);
          return;
        }
        s->object_id = req.object_id();
        s->size = n;
        memcpy(s->data, ep.payload(), n);
      }
      ep.reply_written(req, n);
      return;
    }
    case Request::kReadFieldNumber: {
      uint32_t n = req.read().size();
      if (echo && (s == nullptr || s->size < n)) {
        n = s == nullptr ? 0 : s->size;
      }
      ep.reply_data(req, n, [&](uint8_t* out) {
        if (echo) {
          memcpy(out, s->data, n);
        }
      });
      return;
    }
    case Request::kReleaseFieldNumber:
      if (s != nullptr) {
        s->object_id = 0;
      }
      return;
    case Request::kCancelFieldNumber:
      return;
    default:
      ep.reply(req, -ENOTSUP);
      return;
  }
}

}  // namespace

int main(int argc, char** argv) {
  static Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok() || argc < 2) {
    return 1;
  }
  const bool echo = strcmp(argv[1], "echo") == 0;
  if (argc > 2) {
    ep.set_batch(atoi(argv[2]));
  }
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    handle(ep, *req, echo);
  }
  return 0;
}
