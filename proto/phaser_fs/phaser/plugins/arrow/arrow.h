#pragma once

/* Freestanding stub: DaveOS does not link Arrow. Enough surface for generated
 * Phaser message methods to compile; all operations are no-ops / unimplemented. */

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct ArrowSchema;
struct ArrowArray;

namespace phaser {

class Message;

namespace arrow {

class TypeSet {
 public:
  bool Visit(const void* /*buffer*/, uint32_t /*offset*/) { return true; }
};

class SchemaBuilder {
 public:
  class TypeGuard {
   public:
    TypeGuard(SchemaBuilder& /*builder*/, std::string_view /*name*/) {}
    bool cycle() const { return false; }
  };

  void BeginStruct(std::string_view /*name*/, bool /*nullable*/) {}
  void EndStruct() {}
  void BeginList(std::string_view /*name*/, bool /*nullable*/) {}
  void EndList() {}
  void AddUInt32(std::string_view /*name*/, bool /*nullable*/) {}
  void AddInt32(std::string_view /*name*/, bool /*nullable*/) {}
  void AddUInt64(std::string_view /*name*/, bool /*nullable*/) {}
  void AddInt64(std::string_view /*name*/, bool /*nullable*/) {}
  void AddBool(std::string_view /*name*/, bool /*nullable*/) {}
  void AddString(std::string_view /*name*/, bool /*nullable*/) {}
  void AddBinary(std::string_view /*name*/, bool /*nullable*/) {}
  absl::Status status() const { return absl::OkStatus(); }
  absl::Status Finish(struct ArrowSchema* /*schema*/) {
    return absl::UnimplementedError("Arrow is not available on DaveOS");
  }
};

class FieldWriter {
 public:
  FieldWriter Child(int /*index*/) const { return FieldWriter{}; }
  FieldWriter Values() const { return FieldWriter{}; }
  absl::Status UInt32(uint32_t /*value*/) { return absl::OkStatus(); }
  absl::Status Int32(int32_t /*value*/) { return absl::OkStatus(); }
  absl::Status UInt64(uint64_t /*value*/) { return absl::OkStatus(); }
  absl::Status Int64(int64_t /*value*/) { return absl::OkStatus(); }
  absl::Status Float(float /*value*/) { return absl::OkStatus(); }
  absl::Status Double(double /*value*/) { return absl::OkStatus(); }
  absl::Status Bool(bool /*value*/) { return absl::OkStatus(); }
  absl::Status String(std::string_view /*value*/) { return absl::OkStatus(); }
  absl::Status Binary(std::string_view /*value*/) { return absl::OkStatus(); }
  absl::Status Null() { return absl::OkStatus(); }
  absl::Status FinishStruct() { return absl::OkStatus(); }
  absl::Status NullStruct() { return absl::OkStatus(); }
  absl::Status FinishList(int64_t /*count*/) { return absl::OkStatus(); }
  absl::Status FinishFixed(int32_t /*count*/) { return absl::OkStatus(); }
  absl::Status NullUnion() { return absl::OkStatus(); }
  FieldWriter UnionChild(int /*child_index*/) const { return FieldWriter{}; }
  absl::Status status() const { return absl::OkStatus(); }
};

class FieldReader {
 public:
  FieldReader Child(int /*index*/) const { return FieldReader{}; }
  FieldReader Element(int /*index*/) const { return FieldReader{}; }
  bool IsNull() const { return true; }
  int64_t length() const { return 0; }
  absl::StatusOr<uint32_t> UInt32() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<int32_t> Int32() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<uint64_t> UInt64() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<int64_t> Int64() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<bool> Bool() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<std::string_view> String() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::StatusOr<std::string_view> Binary() const {
    return absl::FailedPreconditionError("Arrow value is null");
  }
  absl::Status status() const { return absl::OkStatus(); }
};

template <typename Message>
absl::Status MessagesToArrow(absl::Span<const Message> /*messages*/,
                             struct ArrowSchema* /*schema*/,
                             struct ArrowArray* /*array*/) {
  return absl::UnimplementedError("Arrow is not available on DaveOS");
}

template <typename Message>
absl::Status MessagesFromArrow(const struct ArrowSchema* /*schema*/,
                               const struct ArrowArray* /*array*/,
                               std::vector<Message>* /*out*/) {
  return absl::UnimplementedError("Arrow is not available on DaveOS");
}

}  // namespace arrow
}  // namespace phaser
