#pragma once

#include "kresult.h"

#include <cstdint>

class TrapFrame;

/* Queue one positioned read, write, or fsync. The worker runs it later. */
[[nodiscard]] int64_t aio_submit(TrapFrame* tf, uintptr_t req_uaddr);
