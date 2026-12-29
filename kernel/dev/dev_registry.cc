#include "dev_registry.h"

#include <new>
#include <string.h>

namespace {

struct ChrNode {
  std::unique_ptr<LoadedDevice> proto;
  Module* owner = nullptr;
  ChrNode* next = nullptr;
};

struct BlkNode {
  std::unique_ptr<BlockDriver> driver;
  BlkNode* next = nullptr;
};

ChrNode* g_chr = nullptr;
BlkNode* g_blk = nullptr;

}  // namespace

namespace DevRegistry {

KStatus add(std::unique_ptr<LoadedDevice> prototype, Module* owner) {
  if (!prototype || prototype->rdev() == 0) {
    return kerr(KError::Inval);
  }
  for (ChrNode* n = g_chr; n != nullptr; n = n->next) {
    if (n->proto && n->proto->rdev() == prototype->rdev()) {
      return kerr(KError::Exist);
    }
  }
  auto* node = new (std::nothrow) ChrNode{};
  if (node == nullptr) {
    return kerr(KError::Nomem);
  }
  node->proto = std::move(prototype);
  node->owner = owner;
  node->next = g_chr;
  g_chr = node;
  return kok();
}

static void remove_matching(Module* owner, uint32_t rdev) {
  ChrNode** link = &g_chr;
  while (*link != nullptr) {
    if ((*link)->owner == owner &&
        (rdev == 0 || (*link)->proto->rdev() == rdev)) {
      ChrNode* dead = *link;
      *link = dead->next;
      delete dead;
    } else {
      link = &(*link)->next;
    }
  }
}

void remove(uint32_t rdev, Module* owner) {
  if (rdev != 0) {
    remove_matching(owner, rdev);
  }
}

void remove_module_devices(Module* owner) {
  if (owner != nullptr) {
    remove_matching(owner, 0);
  }
}

KResult<std::unique_ptr<LoadedDevice>> open(uint32_t rdev, int flags) {
  for (ChrNode* n = g_chr; n != nullptr; n = n->next) {
    if (n->proto && n->proto->rdev() == rdev) {
      return n->proto->open(flags);
    }
  }
  return kerr_t<std::unique_ptr<LoadedDevice>>(KError::NotFound);
}

size_t chr_count() {
  size_t n = 0;
  for (ChrNode* c = g_chr; c != nullptr; c = c->next) {
    if (c->proto) {
      n++;
    }
  }
  return n;
}

LoadedDevice* chr_at(size_t index) {
  size_t i = 0;
  for (ChrNode* c = g_chr; c != nullptr; c = c->next) {
    if (!c->proto) {
      continue;
    }
    if (i == index) {
      return c->proto.get();
    }
    i++;
  }
  return nullptr;
}

LoadedDevice* chr_by_name(const char* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (ChrNode* c = g_chr; c != nullptr; c = c->next) {
    if (c->proto && c->proto->name() != nullptr &&
        strcmp(c->proto->name(), name) == 0) {
      return c->proto.get();
    }
  }
  return nullptr;
}

KStatus add_block(std::unique_ptr<BlockDriver> driver) {
  if (!driver || driver->name() == nullptr) {
    return kerr(KError::Inval);
  }
  auto* node = new (std::nothrow) BlkNode{};
  if (node == nullptr) {
    return kerr(KError::Nomem);
  }
  node->driver = std::move(driver);
  node->next = g_blk;
  g_blk = node;
  return kok();
}

void remove_block(const char* name) {
  if (name == nullptr) {
    return;
  }
  BlkNode** link = &g_blk;
  while (*link != nullptr) {
    if ((*link)->driver && (*link)->driver->name() != nullptr &&
        strcmp((*link)->driver->name(), name) == 0) {
      BlkNode* dead = *link;
      *link = dead->next;
      delete dead;
      return;
    }
    link = &(*link)->next;
  }
}

std::unique_ptr<BlockDevice> probe_block() {
  for (BlkNode* n = g_blk; n != nullptr; n = n->next) {
    if (!n->driver) {
      continue;
    }
    auto dev = n->driver->probe();
    if (dev) {
      return dev;
    }
  }
  return {};
}

size_t block_driver_count() {
  size_t n = 0;
  for (BlkNode* b = g_blk; b != nullptr; b = b->next) {
    if (b->driver) {
      n++;
    }
  }
  return n;
}

BlockDriver* block_driver_at(size_t index) {
  size_t i = 0;
  for (BlkNode* b = g_blk; b != nullptr; b = b->next) {
    if (!b->driver) {
      continue;
    }
    if (i == index) {
      return b->driver.get();
    }
    i++;
  }
  return nullptr;
}

}  // namespace DevRegistry
