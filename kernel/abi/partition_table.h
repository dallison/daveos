#pragma once

#include <stdint.h>

/* Sector ranges, in primary slot order. Empty slots keep their number. */
#define DAVEOS_PARTITION_SLOTS 4u

typedef struct DaveosPartitionTable {
  struct {
    uint32_t start;
    uint32_t count;
  } slots[DAVEOS_PARTITION_SLOTS];
} DaveosPartitionTable;
