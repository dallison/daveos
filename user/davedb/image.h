// SPDX-License-Identifier: Apache-2.0
// One program file: its ELF symbols and the DWARF 4 that DaveCC emits.
// Every address in this header is a file address (as linked). The debugger
// adds the load bias to reach a running process.

#pragma once

#include "result.h"

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

enum class LocKind { None, Reg, FrameBase, Address, RegOffset };

enum class TypeKind {
  Unknown,
  Void,
  Signed,
  Unsigned,
  Char,
  Bool,
  Float,
  Pointer,
  Reference,
  Struct,
  Array,
  Enum,
  Typedef,
  Const,
  Volatile,
};

// A struct field, or an enumerator (offset holds its value).
struct Member {
  std::string name;
  int64_t offset = 0;
  int type = -1;
  uint64_t type_ref = 0;
};

struct Type {
  TypeKind kind = TypeKind::Unknown;
  uint32_t size = 0;
  uint32_t count = 0;  // array elements
  std::string name;
  int target = -1;  // pointee, element, or the type a qualifier wraps
  std::vector<Member> members;
  uint64_t die = 0;  // .debug_info offsets, used while loading
  uint64_t target_ref = 0;
};

struct Symbol {
  std::string name;     // demangled, without parameters
  std::string linkage;  // as spelled in the symbol table
  uint64_t value = 0;
  uint64_t size = 0;
  bool func = false;
};

struct Function {
  std::string name;
  uint64_t lo = 0;
  uint64_t hi = 0;
};

// A row of the line table. line 0 ends a sequence.
struct LineEntry {
  uint64_t addr = 0;
  int line = 0;
  uint32_t file = 0;
};

struct Variable {
  std::string name;
  uint64_t lo = 0;  // scope: [lo, hi)
  uint64_t hi = 0;
  LocKind kind = LocKind::None;  // None: the compiler gave no location
  int reg = 0;
  int64_t offset = 0;
  int type = -1;
  bool param = false;
  uint64_t type_ref = 0;

  bool global() const { return lo == 0 && hi == ~0ull; }
};

// What the parsers fill in. Image wraps it with queries.
struct ImageData {
  std::vector<Symbol> syms;
  std::vector<Function> funcs;
  std::vector<LineEntry> lines;
  std::vector<Variable> vars;
  std::vector<Type> types;
  std::vector<std::string> files;
  std::map<std::string, uint32_t, std::less<>> file_index;
  std::vector<uint32_t> func_syms;  // function symbols, sorted by address
  uint64_t load_vaddr = 0;
  uint64_t text_end = 0;  // end of the highest executable segment
  bool is_dyn = false;
  std::string error;

  uint32_t intern_file(const std::string& name);
};

class Image {
 public:
  static Result<Image> load(const std::string& path);

  const std::string& path() const { return path_; }
  bool pie() const { return d_.is_dyn; }
  uint64_t load_vaddr() const { return d_.load_vaddr; }
  bool has_line_info() const { return !d_.lines.empty(); }
  // Line rows alone are debug information: a file built without -g has
  // neither rows nor function descriptions.
  bool has_debug_info() const { return !d_.lines.empty() || !d_.funcs.empty(); }
  // Parse complaint, empty when the debug info read cleanly.
  const std::string& warning() const { return d_.error; }

  std::span<const Symbol> symbols() const { return d_.syms; }
  std::span<const Function> functions() const { return d_.funcs; }
  std::span<const LineEntry> lines() const { return d_.lines; }
  std::span<const Variable> variables() const { return d_.vars; }
  std::span<const std::string> files() const { return d_.files; }

  const std::string& file_name(uint32_t index) const;

  // Types. -1 is "no type information".
  const Type* type(int index) const;
  // The type under typedefs and cv-qualifiers.
  int strip_type(int index) const;
  std::string type_name(int index) const;
  uint32_t type_size(int index) const;
  // A named type ("int", "unsigned long", "Session"), -1 when unknown.
  int find_type(std::string_view name) const;

  // Prefers a function when a name is both code and data. Matches the
  // demangled or the linkage spelling.
  const Symbol* find_symbol(std::string_view name) const;
  const Function* find_function(std::string_view name) const;
  // Address of a function or symbol by name.
  Result<uint64_t> address_of(std::string_view name) const;

  const Function* function_at(uint64_t addr) const;
  const Symbol* symbol_at(uint64_t addr) const;
  // The row covering |addr|. Code before a function's first row (DaveCC
  // gives the prologue no row) belongs to that first row.
  const LineEntry* line_at(uint64_t addr) const;
  // Function name, else symbol name, else empty.
  std::string name_at(uint64_t addr) const;
  // Start of the function or symbol containing |addr|, 0 when unknown.
  uint64_t function_start(uint64_t addr) const;
  // Innermost variable called |name| whose scope covers |pc|.
  const Variable* variable_at(std::string_view name, uint64_t pc) const;

  // Where "break FUNC" stops: the first line row at or after the entry.
  uint64_t after_prologue(uint64_t entry) const;
  // Lowest address of each run of rows for |line| in a file whose path ends
  // with |file| (any file when |file| is empty).
  std::vector<uint64_t> addresses_for_line(std::string_view file,
                                           int line) const;

 private:
  std::string path_;
  ImageData d_;
};

// True when |path| ends with |suffix| at a path component boundary.
bool path_ends_with(std::string_view path, std::string_view suffix);
std::string_view base_name(std::string_view path);
// "ns::Class::method" from an Itanium symbol; the input when not mangled.
std::string demangle(std::string_view linkage);

}  // namespace davedb
