#pragma once

#include "file.h"
#include "kresult.h"
#include "vfs.h"

#include <cstddef>
#include <cstdint>

namespace subspace {

/*
 * Create a named file under /dev/shm, back it with shared pages, and
 * return an open File. Kernel init of the contents uses shm_kwrite /
 * shm_kfill (pages need not be contiguous in VA).
 */
struct ShmFile {
  KRefPtr<File> file;
  KRefPtr<Vnode> vnode;
  size_t size = 0;
};

[[nodiscard]] KResult<ShmFile> shm_create(const char* name, size_t size,
                                          bool contiguous = false,
                                          bool anonymous = false,
                                          uintptr_t prefer_below = 0);

[[nodiscard]] KStatus shm_kfill(Vnode* vn, size_t offset, uint8_t value,
                                size_t len) pre(vn != nullptr);
[[nodiscard]] KStatus shm_kwrite(Vnode* vn, size_t offset, const void* src,
                                 size_t len) pre(vn != nullptr)
    pre(src != nullptr || len == 0);
[[nodiscard]] KStatus shm_kread(Vnode* vn, size_t offset, void* dst, size_t len)
    pre(vn != nullptr) pre(dst != nullptr || len == 0);

/*
 * Kernel pointer to |len| bytes at |offset| when the range lies in one SHM
 * page. nullptr if it would span a page boundary — use shm_kread/shm_kwrite
 * or split the access. Safe for naturally aligned atomics (8 B on 8 B).
 */
[[nodiscard]] void* shm_kptr(Vnode* vn, size_t offset, size_t len);

}  // namespace subspace
