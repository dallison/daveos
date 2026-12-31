#include "net.h"

#include "ipv4.h"
#if DAVEOS_CONFIG_SERVICES
#include "dev/service_transport.h"
#endif
#if DAVEOS_CONFIG_IPV6
#include "ipv6.h"
#endif

#include <new>
#include <string.h>

void LoopbackDevice::mac(uint8_t out[6]) const {
  if (out != nullptr) {
    memset(out, 0, 6);
  }
}

KStatus LoopbackDevice::transmit(std::span<const uint8_t> frame) {
#if DAVEOS_CONFIG_SERVICES
  (void)frame;
  return kerr(KError::Notsup);  // lo is an index only; netd loops frames back.
#else
  Ipv4::input(this, frame);
  return kok();
#endif
}

namespace {

struct NetNode {
  std::unique_ptr<NetDevice> dev;
  NetNode* next = nullptr;
};

NetNode* g_net = nullptr;

}  // namespace

namespace NetRegistry {

KStatus add(std::unique_ptr<NetDevice> dev) {
  if (!dev || dev->name() == nullptr || dev->name()[0] == '\0') {
    return kerr(KError::Inval);
  }
  for (NetNode* n = g_net; n != nullptr; n = n->next) {
    if (n->dev && n->dev->name() != nullptr &&
        strcmp(n->dev->name(), dev->name()) == 0) {
      return kerr(KError::Exist);
    }
  }
  auto* node = new (std::nothrow) NetNode{};
  if (node == nullptr) {
    return kerr(KError::Nomem);
  }
#if DAVEOS_CONFIG_SERVICES
  if (auto st = service_net_add(*dev); !st) {
    delete node;
    return st;
  }
#endif
  node->dev = std::move(dev);
  node->next = g_net;
  g_net = node;
  return kok();
}

void remove(const char* name) {
  if (name == nullptr) {
    return;
  }
  NetNode** link = &g_net;
  while (*link != nullptr) {
    if ((*link)->dev && (*link)->dev->name() != nullptr &&
        strcmp((*link)->dev->name(), name) == 0) {
      NetNode* dead = *link;
      *link = dead->next;
      /* Ifaces point at the device; forget it before deleting so no
       * stack path can dereference the freed object. */
#if DAVEOS_CONFIG_SERVICES
      service_net_remove(*dead->dev);
#else
      Ipv4::device_removed(dead->dev.get());
#if DAVEOS_CONFIG_IPV6
      Ipv6::device_removed(dead->dev.get());
#endif
#endif
      delete dead;
      return;
    }
    link = &(*link)->next;
  }
}

NetDevice* find(const char* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (NetNode* n = g_net; n != nullptr; n = n->next) {
    if (n->dev && n->dev->name() != nullptr &&
        strcmp(n->dev->name(), name) == 0) {
      return n->dev.get();
    }
  }
  return nullptr;
}

size_t count() {
  size_t n = 0;
  for (NetNode* c = g_net; c != nullptr; c = c->next) {
    if (c->dev) {
      n++;
    }
  }
  return n;
}

NetDevice* at(size_t index) {
  size_t i = 0;
  for (NetNode* c = g_net; c != nullptr; c = c->next) {
    if (!c->dev) {
      continue;
    }
    if (i == index) {
      return c->dev.get();
    }
    i++;
  }
  return nullptr;
}

}  // namespace NetRegistry
