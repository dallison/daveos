#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel symbol export table for ET_DYN .ko relocation.
 * Entries are listed explicitly in kapi.cc (DaveCC does not emit custom
 * input sections reliably into the linker script KEEP() regions).
 */
struct KernelExport {
  const char* name;
  void* addr;
};

#define EXPORT_SYMBOL(sym) /* documented at definition site in kapi.cc */

const KernelExport* kernel_exports_begin();
const KernelExport* kernel_exports_end();
void* kernel_export_lookup(const char* name);
