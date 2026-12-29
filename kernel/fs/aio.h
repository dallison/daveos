#pragma once

#include "kresult.h"

#include <cstdint>

class TrapFrame;

/* Start the persistent aio worker so its kernel stack is not charged to
 * the first process that submits a request. */
[[nodiscard]] bool aio_init();

/* Queue one positioned read, write, or fsync. The worker runs it later. */
[[nodiscard]] int64_t aio_submit(TrapFrame* tf, uintptr_t req_uaddr);
