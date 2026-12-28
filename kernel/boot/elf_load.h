#pragma once

#include "kresult.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>
#include <span>

/*
 * In-memory AArch64 ELF64 loader (PT_LOAD only). Holds a view of the
 * image and maps segments into a user address space.
 */
class ElfLoader {
 public:
  explicit ElfLoader(std::span<const uint8_t> image) pre(!image.empty());
  ElfLoader(const void* image, size_t len)
      pre(image != nullptr)
      pre(len > 0)
      : ElfLoader(std::span<const uint8_t>(
            static_cast<const uint8_t*>(image), len)) {}

  [[nodiscard]] bool valid() const;

  /* e_entry, or 0 if !valid(). */
  [[nodiscard]] uintptr_t entry() const;

  /* Map all PT_LOAD segments into |as|. Does not clear existing mappings. */
  [[nodiscard]] KStatus load_into(AddrSpace& as) const
      pre(as.root != nullptr);

  static constexpr size_t kMinPagedText = 8u << 20;

  /* Optional output: one full-page, file-backed RX range reserved as a
   * VMA but left for the caller's private file fault handler. */
  struct DeferredText {
    uintptr_t start = 0;
    uintptr_t end = 0;
    size_t file_off = 0;
  };

  /*
   * Map PT_LOAD the same way, reading file bytes through |read| instead of
   * from the in-memory image. The header and program headers still come
   * from the image; |file_size| is the real file, which may be far larger.
   */
  using FileRead = bool (*)(void* ctx, uint64_t offset, void* dst, size_t len);
  [[nodiscard]] KStatus load_from_reader(AddrSpace& as, size_t file_size,
                                        FileRead read, void* ctx,
                                        DeferredText* text = nullptr,
                                        uintptr_t bias = 0) const
      pre(as.root != nullptr);

  /*
   * PT_INTERP path from the image (NUL-terminated in |buf|). Returns false
   * when the image has no interpreter.
   */
  [[nodiscard]] bool interp_path(char* buf, size_t buflen) const;

  /* Program header table location inside the file image. */
  [[nodiscard]] bool phdrs(const void** phdr_out, uint16_t* phnum_out,
                           uint16_t* phentsize_out) const;

  /*
   * PT_TLS template. memsz==0 if the image has no TLS segment.
   * |file_off|/|filesz| locate initialized .tdata bytes inside the image.
   */
  struct TlsInfo {
    size_t memsz = 0;
    size_t filesz = 0;
    size_t align = 16;
    size_t file_off = 0;
  };
  [[nodiscard]] TlsInfo tls_info() const;

 private:
  [[nodiscard]] KStatus map_segment(AddrSpace& as, const void* phdr) const;
  [[nodiscard]] KStatus map_segment_from_reader(
      AddrSpace& as, const void* phdr, size_t file_size, FileRead read,
      void* ctx, DeferredText* text, uintptr_t bias) const;
  static unsigned flags_for_phdr(uint32_t p_flags);
  static uintptr_t align_down(uintptr_t value, uintptr_t align);
  static uintptr_t align_up(uintptr_t value, uintptr_t align);

  std::span<const uint8_t> image_;
};

static_assert(KernelObject<ElfLoader>);

