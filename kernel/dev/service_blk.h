#pragma once

#include "block.h"
#include "kresult.h"

#include <memory>

class ServiceEndpoint;

#if DAVEOS_CONFIG_SERVICES
[[nodiscard]] KResult<int64_t> service_blk_ioctl(ServiceEndpoint& ep,
                                                 unsigned long req,
                                                 uintptr_t arg);
/* Consume the announced virtio-blk device for exclusive root ext4d use. */
[[nodiscard]] std::unique_ptr<BlockDevice> service_blk_take();
#endif
