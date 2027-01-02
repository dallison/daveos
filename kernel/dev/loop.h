#pragma once

#include "block.h"
#include "kref.h"
#include "kresult.h"
#include "vfs.h"

#include <cstdint>

inline constexpr size_t LOOP_PATH_MAX = 64;

// One attachment to one generation of loopd. Offsets and lengths are bytes.
class LoopBackend {
 public:
  virtual ~LoopBackend() = default;
  virtual KStatus transfer(uint64_t off, size_t len, void* out, const void* in) = 0;
  virtual KStatus flush() = 0;
  virtual KStatus detach() = 0;
};

[[nodiscard]] KResult<std::unique_ptr<LoopBackend>> service_loop_attach(
    KRefPtr<Vnode> file, uint64_t& bytes);

/*
 * A regular file presented as a 512-byte block device. Unattached loops
 * report a size of zero; reads and writes fail until a file is bound.
 */
class LoopDevice : public BlockDevice {
 public:
  [[nodiscard]] KStatus bind(KRefPtr<Vnode> file, uint64_t bytes);
  [[nodiscard]] KStatus unbind();
  [[nodiscard]] bool attached() const { return static_cast<bool>(file_); }
  [[nodiscard]] bool delegated() const { return static_cast<bool>(backend_); }
  [[nodiscard]] uint64_t generation() const { return generation_; }
  [[nodiscard]] Vnode* file() const { return file_.get(); }
  // The device is static. References pin its current backing, not its storage.
  void ref() { ++pins_; }
  void put();
  void retire(int index) { retire_index_ = index; }
  [[nodiscard]] bool retiring() const { return retire_index_ >= 0; }
  [[nodiscard]] bool pinned() const { return pins_ != 0; }

  [[nodiscard]] uint32_t block_count() const override;
  [[nodiscard]] KStatus read(uint32_t block, std::span<uint8_t> out) override;
  [[nodiscard]] KStatus write(uint32_t block,
                              std::span<const uint8_t> in) override;
  [[nodiscard]] KStatus read_sectors(uint32_t sector, uint32_t count,
                                     void* out) override;
  [[nodiscard]] KStatus write_sectors(uint32_t sector, uint32_t count,
                                      const void* in) override;
  [[nodiscard]] KStatus flush() override;

 private:
  [[nodiscard]] KStatus copy_from_file(uint64_t off, void* dst, size_t len);
  [[nodiscard]] KStatus copy_to_file(uint64_t off, const void* src, size_t len);

  KRefPtr<Vnode> file_;
  std::unique_ptr<LoopBackend> backend_;
  uint64_t generation_ = 0;
  uint64_t size_ = 0;
  unsigned pins_ = 0;
  int retire_index_ = -1;
};

namespace LoopCtl {

void init();
[[nodiscard]] bool is_loop(uint32_t rdev);
[[nodiscard]] int index_of(uint32_t rdev);
[[nodiscard]] LoopDevice* device(int index);
// Includes automatic attachments, which device() deliberately hides.
[[nodiscard]] bool uses_backing(const Vnode* file);
[[nodiscard]] const char* path(int index);

[[nodiscard]] KStatus attach_vnode(int index, KRefPtr<Vnode> file,
                                   const char* path);
[[nodiscard]] KStatus attach_path(int index, std::string_view path, Vnode* cwd);
[[nodiscard]] KResult<int> attach_free(KRefPtr<Vnode> file, const char* path);
[[nodiscard]] KStatus detach(int index);

[[nodiscard]] KResult<int64_t> ioctl(uint32_t rdev, unsigned long req,
                                    uintptr_t arg);

}  // namespace LoopCtl
