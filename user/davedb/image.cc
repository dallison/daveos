// SPDX-License-Identifier: Apache-2.0
// Reads the DWARF 4 that DaveCC emits: 32-bit .debug_info / .debug_line /
// .debug_abbrev / .debug_str / .debug_loc, plus the ELF symbol table.

#include "image.h"

#include "arch/isa.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace davedb {

uint32_t ImageData::intern_file(const std::string& name) {
  if (files.empty()) {
    files.emplace_back();  // index 0: unknown
  }
  auto it = file_index.find(name);
  if (it != file_index.end()) {
    return it->second;
  }
  uint32_t index = static_cast<uint32_t>(files.size());
  files.push_back(name);
  file_index.emplace(name, index);
  return index;
}

namespace {

constexpr uint8_t kFormAddr = 0x01;
constexpr uint8_t kFormBlock2 = 0x03;
constexpr uint8_t kFormBlock4 = 0x04;
constexpr uint8_t kFormData2 = 0x05;
constexpr uint8_t kFormData4 = 0x06;
constexpr uint8_t kFormData8 = 0x07;
constexpr uint8_t kFormString = 0x08;
constexpr uint8_t kFormBlock = 0x09;
constexpr uint8_t kFormBlock1 = 0x0a;
constexpr uint8_t kFormData1 = 0x0b;
constexpr uint8_t kFormFlag = 0x0c;
constexpr uint8_t kFormSdata = 0x0d;
constexpr uint8_t kFormStrp = 0x0e;
constexpr uint8_t kFormUdata = 0x0f;
constexpr uint8_t kFormRefAddr = 0x10;
constexpr uint8_t kFormRef1 = 0x11;
constexpr uint8_t kFormRef2 = 0x12;
constexpr uint8_t kFormRef4 = 0x13;
constexpr uint8_t kFormRef8 = 0x14;
constexpr uint8_t kFormRefUdata = 0x15;
constexpr uint8_t kFormIndirect = 0x16;
constexpr uint8_t kFormSecOffset = 0x17;
constexpr uint8_t kFormExprloc = 0x18;
constexpr uint8_t kFormFlagPresent = 0x19;
constexpr uint8_t kFormRefSig8 = 0x20;

constexpr uint16_t kAtName = 0x03;
constexpr uint16_t kAtLowPc = 0x11;
constexpr uint16_t kAtHighPc = 0x12;
constexpr uint16_t kAtCompDir = 0x1b;
constexpr uint16_t kAtLocation = 0x02;
constexpr uint16_t kAtByteSize = 0x0b;
constexpr uint16_t kAtConstValue = 0x1c;
constexpr uint16_t kAtUpperBound = 0x2f;
constexpr uint16_t kAtCount = 0x37;
constexpr uint16_t kAtMemberLocation = 0x38;
constexpr uint16_t kAtEncoding = 0x3e;
constexpr uint16_t kAtType = 0x49;

constexpr uint16_t kTagArray = 0x01;
constexpr uint16_t kTagClass = 0x02;
constexpr uint16_t kTagEnum = 0x04;
constexpr uint16_t kTagFormal = 0x05;
constexpr uint16_t kTagLexicalBlock = 0x0b;
constexpr uint16_t kTagMember = 0x0d;
constexpr uint16_t kTagPointer = 0x0f;
constexpr uint16_t kTagReference = 0x10;
constexpr uint16_t kTagStruct = 0x13;
constexpr uint16_t kTagTypedef = 0x16;
constexpr uint16_t kTagUnion = 0x17;
constexpr uint16_t kTagSubrange = 0x21;
constexpr uint16_t kTagBase = 0x24;
constexpr uint16_t kTagConst = 0x26;
constexpr uint16_t kTagEnumerator = 0x28;
constexpr uint16_t kTagSubprogram = 0x2e;
constexpr uint16_t kTagVariable = 0x34;
constexpr uint16_t kTagVolatile = 0x35;
constexpr uint16_t kTagUnspecified = 0x3b;
constexpr uint16_t kTagRvalueReference = 0x42;

constexpr uint8_t kAteBoolean = 0x02;
constexpr uint8_t kAteFloat = 0x04;
constexpr uint8_t kAteSigned = 0x05;
constexpr uint8_t kAteSignedChar = 0x06;
constexpr uint8_t kAteUnsignedChar = 0x08;
constexpr uint8_t kAteUtf = 0x10;

constexpr uint8_t kOpAddr = 0x03;
constexpr uint8_t kOpFbreg = 0x91;
constexpr uint8_t kOpReg0 = 0x50;
constexpr uint8_t kOpReg31 = 0x6f;
constexpr uint8_t kOpBreg0 = 0x70;
constexpr uint8_t kOpBreg31 = 0x8f;

struct Cursor {
  const uint8_t* p;
  const uint8_t* end;
  bool ok = true;

  bool need(size_t n) {
    if (!ok || p == nullptr || p + n > end) {
      ok = false;
      return false;
    }
    return true;
  }

  uint8_t u8() {
    if (!need(1)) {
      return 0;
    }
    return *p++;
  }

  uint16_t u16() {
    if (!need(2)) {
      return 0;
    }
    uint16_t v;
    memcpy(&v, p, 2);
    p += 2;
    return v;
  }

  uint32_t u32() {
    if (!need(4)) {
      return 0;
    }
    uint32_t v;
    memcpy(&v, p, 4);
    p += 4;
    return v;
  }

  uint64_t u64() {
    if (!need(8)) {
      return 0;
    }
    uint64_t v;
    memcpy(&v, p, 8);
    p += 8;
    return v;
  }

  uint64_t uleb() {
    uint64_t v = 0;
    int shift = 0;
    for (;;) {
      uint8_t b = u8();
      if (!ok) {
        return 0;
      }
      v |= static_cast<uint64_t>(b & 0x7f) << shift;
      if ((b & 0x80) == 0) {
        return v;
      }
      shift += 7;
      if (shift > 63) {
        ok = false;
        return 0;
      }
    }
  }

  int64_t sleb() {
    uint64_t v = 0;
    int shift = 0;
    uint8_t b = 0;
    for (;;) {
      b = u8();
      if (!ok) {
        return 0;
      }
      v |= static_cast<uint64_t>(b & 0x7f) << shift;
      shift += 7;
      if ((b & 0x80) == 0) {
        break;
      }
      if (shift > 63) {
        ok = false;
        return 0;
      }
    }
    if (shift < 64 && (b & 0x40) != 0) {
      v |= ~0ull << shift;
    }
    return static_cast<int64_t>(v);
  }

  std::string cstr() {
    if (!ok) {
      return {};
    }
    const uint8_t* s = p;
    while (p < end && *p != 0) {
      p++;
    }
    if (p >= end) {
      ok = false;
      return {};
    }
    std::string out(reinterpret_cast<const char*>(s),
                    static_cast<size_t>(p - s));
    p++;
    return out;
  }

  void skip(size_t n) {
    if (!need(n)) {
      return;
    }
    p += n;
  }
};

struct Attr {
  uint64_t name = 0;
  uint64_t form = 0;
};

struct Abbrev {
  uint64_t tag = 0;
  bool children = false;
  std::vector<Attr> attrs;
};

struct Value {
  uint64_t num = 0;
  int64_t snum = 0;
  std::string str;
  std::vector<uint8_t> block;
  uint64_t form = 0;
};

struct Section {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint64_t addr = 0;  // where it is loaded, 0 for a section that is not
};

std::string str_at(Section str, uint64_t off) {
  if (str.data == nullptr || off >= str.size) {
    return {};
  }
  const char* s = reinterpret_cast<const char*>(str.data + off);
  size_t n = 0;
  while (off + n < str.size && s[n] != 0) {
    n++;
  }
  return std::string(s, n);
}

bool read_form(Cursor* c, uint64_t form, uint8_t addr_size, Section debug_str,
               Value* out) {
  out->form = form;
  switch (form) {
    case kFormAddr:
      if (addr_size == 8) {
        out->num = c->u64();
      } else if (addr_size == 4) {
        out->num = c->u32();
      } else {
        c->ok = false;
      }
      return c->ok;
    case kFormBlock1: {
      uint8_t n = c->u8();
      if (!c->need(n)) {
        return false;
      }
      out->block.assign(c->p, c->p + n);
      c->p += n;
      return true;
    }
    case kFormBlock2: {
      uint16_t n = c->u16();
      if (!c->need(n)) {
        return false;
      }
      out->block.assign(c->p, c->p + n);
      c->p += n;
      return true;
    }
    case kFormBlock4: {
      uint32_t n = c->u32();
      if (!c->need(n)) {
        return false;
      }
      out->block.assign(c->p, c->p + n);
      c->p += n;
      return true;
    }
    case kFormBlock:
    case kFormExprloc: {
      uint64_t n = c->uleb();
      if (!c->need(static_cast<size_t>(n))) {
        return false;
      }
      out->block.assign(c->p, c->p + n);
      c->p += n;
      return true;
    }
    case kFormData1:
    case kFormRef1:
    case kFormFlag:
      out->num = c->u8();
      return c->ok;
    case kFormData2:
    case kFormRef2:
      out->num = c->u16();
      return c->ok;
    case kFormData4:
    case kFormRef4:
      out->num = c->u32();
      return c->ok;
    case kFormData8:
    case kFormRef8:
    case kFormRefSig8:
      out->num = c->u64();
      return c->ok;
    case kFormString:
      out->str = c->cstr();
      return c->ok;
    case kFormStrp:
      out->num = c->u32();
      out->str = str_at(debug_str, out->num);
      return c->ok;
    case kFormSdata:
      out->snum = c->sleb();
      out->num = static_cast<uint64_t>(out->snum);
      return c->ok;
    case kFormUdata:
    case kFormRefUdata:
      out->num = c->uleb();
      return c->ok;
    case kFormRefAddr:
    case kFormSecOffset:
      out->num = c->u32();
      return c->ok;
    case kFormFlagPresent:
      out->num = 1;
      return true;
    case kFormIndirect: {
      uint64_t inner = c->uleb();
      if (!c->ok || inner == kFormIndirect) {
        c->ok = false;
        return false;
      }
      return read_form(c, inner, addr_size, debug_str, out);
    }
    default:
      c->ok = false;
      return false;
  }
}

std::vector<Abbrev> parse_abbrevs(Section abbrev, uint64_t offset) {
  std::vector<Abbrev> table;
  if (abbrev.data == nullptr || offset >= abbrev.size) {
    return table;
  }
  Cursor c{abbrev.data + offset, abbrev.data + abbrev.size, true};
  for (;;) {
    uint64_t code = c.uleb();
    if (!c.ok || code == 0) {
      break;
    }
    if (code > 4096) {
      break;
    }
    Abbrev ab;
    ab.tag = c.uleb();
    ab.children = c.u8() != 0;
    if (!c.ok) {
      break;
    }
    for (;;) {
      uint64_t name = c.uleb();
      uint64_t form = c.uleb();
      if (!c.ok) {
        return {};
      }
      if (name == 0 && form == 0) {
        break;
      }
      ab.attrs.push_back(Attr{name, form});
    }
    if (table.size() <= code) {
      table.resize(static_cast<size_t>(code) + 1);
    }
    table[static_cast<size_t>(code)] = std::move(ab);
  }
  return table;
}

bool decode_loc(const uint8_t* b, size_t n, uint8_t addr_size, Variable* var) {
  if (n == 1 && b[0] >= kOpReg0 && b[0] <= kOpReg31) {
    var->kind = LocKind::Reg;
    var->reg = b[0] - kOpReg0;
    return true;
  }
  if (n >= 2 && b[0] == kOpFbreg) {
    Cursor c{b + 1, b + n, true};
    var->kind = LocKind::FrameBase;
    var->offset = c.sleb();
    return c.ok && c.p == c.end;
  }
  if (n >= 2 && b[0] >= kOpBreg0 && b[0] <= kOpBreg31) {
    Cursor c{b + 1, b + n, true};
    var->kind = LocKind::RegOffset;
    var->reg = b[0] - kOpBreg0;
    var->offset = c.sleb();
    return c.ok && c.p == c.end;
  }
  if (n == static_cast<size_t>(1 + addr_size) && b[0] == kOpAddr &&
      addr_size == 8) {
    uint64_t addr;
    memcpy(&addr, b + 1, 8);
    var->kind = LocKind::Address;
    var->offset = static_cast<int64_t>(addr);
    return true;
  }
  return false;
}

// One Variable per location-list entry; each covers its own address range.
size_t add_loc_list(Section loc, uint64_t off, uint8_t addr_size,
                    const Variable& proto, std::vector<Variable>* vars) {
  if (loc.data == nullptr || off >= loc.size || addr_size != 8) {
    return 0;
  }
  size_t added = 0;
  Cursor c{loc.data + off, loc.data + loc.size, true};
  uint64_t base = 0;
  while (c.ok && c.p + 16 <= c.end) {
    uint64_t begin = c.u64();
    uint64_t end = c.u64();
    if (!c.ok || (begin == 0 && end == 0)) {
      break;
    }
    if (begin == ~0ull) {
      base = end;
      continue;
    }
    uint16_t n = c.u16();
    if (!c.need(n)) {
      break;
    }
    Variable var = proto;
    if (base + end >= base + begin) {
      var.lo = base + begin;
      var.hi = base + end;
    }
    if (decode_loc(c.p, n, addr_size, &var)) {
      vars->push_back(std::move(var));
      added++;
    }
    c.p += n;
  }
  return added;
}

struct Scope {
  uint64_t lo = 0;
  uint64_t hi = ~0ull;
  bool in_function = false;
};

struct Unit {
  const std::vector<Abbrev>* abbrevs = nullptr;
  uint8_t addr_size = 8;
  Section str;
  Section loc;
  const uint8_t* info = nullptr;  // start of .debug_info
  uint64_t offset = 0;            // this unit's offset in .debug_info
  ImageData* img = nullptr;
  std::string* comp_dir = nullptr;
};

bool is_block_form(uint64_t form) {
  return form == kFormExprloc || form == kFormBlock || form == kFormBlock1 ||
         form == kFormBlock2 || form == kFormBlock4;
}

TypeKind base_kind(uint64_t encoding, uint64_t size) {
  switch (encoding) {
    case kAteBoolean:
      return TypeKind::Bool;
    case kAteFloat:
      return TypeKind::Float;
    case kAteSigned:
      return TypeKind::Signed;
    case kAteSignedChar:
    case kAteUnsignedChar:
      return TypeKind::Char;
    case kAteUtf:
      return size == 1 ? TypeKind::Char : TypeKind::Unsigned;
    default:
      return TypeKind::Unsigned;
  }
}

// Tags that become a Type. Subroutine types are left out: there are
// thousands, and a pointer to one prints fine as a bare address.
TypeKind type_kind_of_tag(uint64_t tag) {
  switch (tag) {
    case kTagBase:
      return TypeKind::Unsigned;  // refined by the encoding
    case kTagPointer:
      return TypeKind::Pointer;
    case kTagReference:
    case kTagRvalueReference:
      return TypeKind::Reference;
    case kTagStruct:
    case kTagClass:
    case kTagUnion:
      return TypeKind::Struct;
    case kTagArray:
      return TypeKind::Array;
    case kTagEnum:
      return TypeKind::Enum;
    case kTagTypedef:
      return TypeKind::Typedef;
    case kTagConst:
      return TypeKind::Const;
    case kTagVolatile:
      return TypeKind::Volatile;
    case kTagUnspecified:
      return TypeKind::Void;
    default:
      return TypeKind::Unknown;
  }
}

void walk_dies(Cursor* c, const Unit& u, Scope scope, int parent_type,
               int depth) {
  ImageData* img = u.img;
  while (c->ok && c->p < c->end) {
    uint64_t die = static_cast<uint64_t>(c->p - u.info);
    uint64_t code = c->uleb();
    if (!c->ok || code == 0) {
      return;
    }
    if (depth > 64 || code >= u.abbrevs->size() ||
        ((*u.abbrevs)[static_cast<size_t>(code)].tag == 0 &&
         (*u.abbrevs)[static_cast<size_t>(code)].attrs.empty())) {
      c->ok = false;
      img->error = "bad abbreviation code";
      return;
    }
    const Abbrev& ab = (*u.abbrevs)[static_cast<size_t>(code)];
    std::string name;
    uint64_t low = 0;
    uint64_t high = 0;
    bool have_low = false;
    bool have_high = false;
    bool high_is_offset = false;
    std::vector<uint8_t> expr;
    bool have_expr = false;
    uint64_t loc_off = 0;
    bool have_loc_off = false;
    uint64_t type_ref = 0;
    uint64_t byte_size = 0;
    uint64_t encoding = 0;
    int64_t member_value = 0;
    uint64_t count = 0;
    for (const Attr& attr : ab.attrs) {
      Value v;
      if (!read_form(c, attr.form, u.addr_size, u.str, &v)) {
        img->error = "unknown DWARF form";
        return;
      }
      switch (attr.name) {
        case kAtName:
          name = std::move(v.str);
          break;
        case kAtCompDir:
          if (u.comp_dir != nullptr && u.comp_dir->empty()) {
            *u.comp_dir = v.str;
          }
          break;
        case kAtLowPc:
          low = v.num;
          have_low = true;
          break;
        case kAtHighPc:
          high = v.num;
          have_high = true;
          high_is_offset = v.form != kFormAddr;
          break;
        case kAtLocation:
          if (is_block_form(v.form)) {
            expr = std::move(v.block);
            have_expr = true;
          } else if (v.form == kFormSecOffset || v.form == kFormData4) {
            loc_off = v.num;
            have_loc_off = true;
          }
          break;
        case kAtType:
          // Every reference form but ref_addr is relative to the unit.
          type_ref = v.form == kFormRefAddr ? v.num : u.offset + v.num;
          break;
        case kAtByteSize:
          byte_size = v.num;
          break;
        case kAtEncoding:
          encoding = v.num;
          break;
        case kAtMemberLocation:
        case kAtConstValue:
          if (!is_block_form(v.form)) {
            member_value = static_cast<int64_t>(v.num);
          }
          break;
        case kAtCount:
          count = v.num;
          break;
        case kAtUpperBound:
          count = v.num + 1;
          break;
        default:
          break;
      }
    }

    Scope inner = scope;
    int child_parent = -1;
    if (ab.tag == kTagSubprogram) {
      inner = Scope{};
      if (have_low && !name.empty()) {
        uint64_t hi = have_high ? (high_is_offset ? low + high : high) : low;
        if (hi > low) {
          img->funcs.push_back(Function{name, low, hi});
          inner = Scope{low, hi, true};
        }
      }
    } else if (ab.tag == kTagLexicalBlock) {
      if (scope.in_function && have_low && have_high) {
        uint64_t hi = high_is_offset ? low + high : high;
        if (low >= scope.lo && hi <= scope.hi && hi > low) {
          inner = Scope{low, hi, true};
        }
      }
    } else if ((ab.tag == kTagVariable || ab.tag == kTagFormal) &&
               !name.empty()) {
      Variable var;
      var.name = name;
      var.lo = scope.lo;
      var.hi = scope.hi;
      var.type_ref = type_ref;
      var.param = ab.tag == kTagFormal;
      bool located = false;
      if (have_expr) {
        located = decode_loc(expr.data(), expr.size(), u.addr_size, &var);
        if (located) {
          img->vars.push_back(var);
        }
      } else if (have_loc_off) {
        located =
            add_loc_list(u.loc, loc_off, u.addr_size, var, &img->vars) != 0;
      }
      // Keep a located-nowhere local so the debugger can say so by name.
      if (!located && scope.in_function) {
        var.kind = LocKind::None;
        img->vars.push_back(std::move(var));
      }
    } else if (ab.tag == kTagMember || ab.tag == kTagEnumerator) {
      if (parent_type >= 0 && !name.empty()) {
        Member m;
        m.name = std::move(name);
        m.offset = member_value;
        m.type_ref = type_ref;
        img->types[static_cast<size_t>(parent_type)].members.push_back(
            std::move(m));
      }
    } else if (ab.tag == kTagSubrange) {
      if (parent_type >= 0 && count != 0) {
        Type& array = img->types[static_cast<size_t>(parent_type)];
        if (array.kind == TypeKind::Array && array.count == 0) {
          array.count = static_cast<uint32_t>(count);
        }
      }
    } else if (TypeKind kind = type_kind_of_tag(ab.tag);
               kind != TypeKind::Unknown) {
      Type t;
      t.kind = ab.tag == kTagBase ? base_kind(encoding, byte_size) : kind;
      t.size = static_cast<uint32_t>(byte_size);
      if (t.size == 0 &&
          (kind == TypeKind::Pointer || kind == TypeKind::Reference)) {
        t.size = u.addr_size;
      }
      t.name = std::move(name);
      t.die = die;
      t.target_ref = type_ref;
      child_parent = static_cast<int>(img->types.size());
      img->types.push_back(std::move(t));
    }
    if (ab.children) {
      walk_dies(c, u, inner, child_parent, depth + 1);
    }
  }
}

void parse_info(Section info, Section abbrev, Section debug_str, Section loc,
                ImageData* img, std::string* comp_dir) {
  if (info.data == nullptr || info.size < 11) {
    return;
  }
  Cursor c{info.data, info.data + info.size, true};
  while (c.ok && c.p + 11 <= c.end) {
    const uint8_t* unit = c.p;
    uint32_t unit_len = c.u32();
    if (unit_len == 0xffffffffu || !c.ok) {
      img->error = "64-bit DWARF unit";
      return;
    }
    const uint8_t* unit_end = c.p + unit_len;
    if (unit_end > info.data + info.size) {
      img->error = "debug_info unit overruns the section";
      return;
    }
    uint16_t version = c.u16();
    uint32_t abbrev_off = c.u32();
    uint8_t addr_size = c.u8();
    if (!c.ok || (version != 2 && version != 3 && version != 4)) {
      c.p = unit_end;
      continue;
    }
    std::vector<Abbrev> table = parse_abbrevs(abbrev, abbrev_off);
    Unit u;
    u.abbrevs = &table;
    u.addr_size = addr_size;
    u.str = debug_str;
    u.loc = loc;
    u.info = info.data;
    u.offset = static_cast<uint64_t>(unit - info.data);
    u.img = img;
    u.comp_dir = comp_dir;
    Cursor dies{c.p, unit_end, true};
    walk_dies(&dies, u, Scope{}, -1, 0);
    if (!dies.ok && img->error.empty()) {
      img->error = "truncated debug_info";
    }
    c.p = unit_end;
  }
}

std::string join_file(const std::vector<std::string>& dirs, uint64_t dir_index,
                      const std::string& name) {
  if (name.empty() || name[0] == '/') {
    return name;
  }
  if (dir_index < dirs.size() && !dirs[static_cast<size_t>(dir_index)].empty()) {
    return dirs[static_cast<size_t>(dir_index)] + "/" + name;
  }
  return name;
}

void parse_lines(Section line, const std::string& comp_dir, ImageData* img) {
  if (line.data == nullptr || line.size < 16) {
    return;
  }
  Cursor c{line.data, line.data + line.size, true};
  while (c.ok && c.p + 4 <= c.end) {
    uint32_t unit_len = c.u32();
    if (unit_len == 0xffffffffu || !c.ok) {
      return;
    }
    if (unit_len == 0) {
      continue;  // padding between two objects' contributions
    }
    const uint8_t* unit_end = c.p + unit_len;
    if (unit_end > line.data + line.size) {
      img->error = "debug_line unit overruns the section";
      return;
    }
    uint16_t version = c.u16();
    uint32_t header_len = c.u32();
    const uint8_t* header_end = c.p + header_len;
    uint8_t min_insn = c.u8();
    if (version >= 4) {
      (void)c.u8();
    }
    (void)c.u8();
    int8_t line_base = static_cast<int8_t>(c.u8());
    uint8_t line_range = c.u8();
    uint8_t opcode_base = c.u8();
    if (!c.ok || opcode_base == 0 || line_range == 0 || header_end > unit_end) {
      c.p = unit_end;
      continue;
    }
    std::vector<uint8_t> std_len(opcode_base, 0);
    for (uint8_t i = 1; i < opcode_base; i++) {
      std_len[i] = c.u8();
    }
    std::vector<std::string> dirs;
    dirs.push_back(comp_dir);
    for (;;) {
      std::string d = c.cstr();
      if (!c.ok) {
        return;
      }
      if (d.empty()) {
        break;
      }
      dirs.push_back(std::move(d));
    }
    std::vector<uint32_t> files;
    files.push_back(0);
    for (;;) {
      std::string name = c.cstr();
      if (!c.ok) {
        return;
      }
      if (name.empty()) {
        break;
      }
      uint64_t dir = c.uleb();
      (void)c.uleb();
      (void)c.uleb();
      files.push_back(img->intern_file(join_file(dirs, dir, name)));
    }
    if (!c.ok) {
      return;
    }
    c.p = header_end;
    uint64_t address = 0;
    int file = 1;
    int lineno = 1;
    bool end_seq = false;
    auto emit = [&](bool is_end) {
      LineEntry row;
      row.addr = address;
      row.line = is_end ? 0 : lineno;
      if (!is_end && file > 0 &&
          static_cast<size_t>(file) < files.size()) {
        row.file = files[static_cast<size_t>(file)];
      }
      img->lines.push_back(row);
    };
    while (c.ok && c.p < unit_end) {
      uint8_t op = c.u8();
      if (!c.ok) {
        break;
      }
      if (op == 0) {
        uint64_t len = c.uleb();
        if (!c.need(static_cast<size_t>(len))) {
          break;
        }
        const uint8_t* ext_end = c.p + len;
        uint8_t ext = c.u8();
        if (ext == 1) {
          emit(true);
          end_seq = true;
          address = 0;
          file = 1;
          lineno = 1;
        } else if (ext == 2 && c.p + 8 <= ext_end) {
          address = c.u64();
          end_seq = false;
        } else if (ext == 3) {
          (void)c.uleb();
        }
        c.p = ext_end;
        continue;
      }
      if (op < opcode_base) {
        switch (op) {
          case 1:
            emit(false);
            break;
          case 2:
            address += c.uleb() * min_insn;
            break;
          case 3:
            lineno += static_cast<int>(c.sleb());
            break;
          case 4:
            file = static_cast<int>(c.uleb());
            break;
          case 5:
            (void)c.uleb();
            break;
          case 8: {
            uint8_t adjusted = static_cast<uint8_t>(255 - opcode_base);
            address += static_cast<uint64_t>(adjusted / line_range) * min_insn;
            break;
          }
          case 9:
            address += c.u16();
            break;
          default:
            for (uint8_t n = 0; n < std_len[op]; n++) {
              (void)c.uleb();
            }
            break;
        }
        continue;
      }
      int adjusted = op - opcode_base;
      address += static_cast<uint64_t>(adjusted / line_range) * min_insn;
      lineno += line_base + (adjusted % line_range);
      emit(false);
      end_seq = false;
    }
    (void)end_seq;
    c.p = unit_end;
  }
}

uint16_t ru16(const uint8_t* p) {
  uint16_t v;
  memcpy(&v, p, 2);
  return v;
}

uint32_t ru32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

uint64_t ru64(const uint8_t* p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}

Section section_by_name(const uint8_t* elf, size_t n, const char* want) {
  if (n < 64 || memcmp(elf, "\x7f""ELF", 4) != 0 || elf[4] != 2 || elf[5] != 1) {
    return {};
  }
  uint64_t shoff = ru64(elf + 40);
  uint16_t shentsize = ru16(elf + 58);
  uint16_t shnum = ru16(elf + 60);
  uint16_t shstrndx = ru16(elf + 62);
  if (shentsize < 64 || shoff + static_cast<uint64_t>(shnum) * shentsize > n) {
    return {};
  }
  if (shstrndx >= shnum) {
    return {};
  }
  const uint8_t* shstr_hdr = elf + shoff + static_cast<uint64_t>(shstrndx) * shentsize;
  uint64_t str_off = ru64(shstr_hdr + 24);
  uint64_t str_size = ru64(shstr_hdr + 32);
  if (str_off + str_size > n) {
    return {};
  }
  for (uint16_t i = 0; i < shnum; i++) {
    const uint8_t* sh = elf + shoff + static_cast<uint64_t>(i) * shentsize;
    uint32_t name = ru32(sh);
    if (name >= str_size) {
      continue;
    }
    const char* nm = reinterpret_cast<const char*>(elf + str_off + name);
    if (strcmp(nm, want) != 0) {
      continue;
    }
    uint64_t off = ru64(sh + 24);
    uint64_t size = ru64(sh + 32);
    if (off + size > n) {
      return {};
    }
    return Section{elf + off, static_cast<size_t>(size), ru64(sh + 16)};
  }
  return {};
}

void parse_symbols(const uint8_t* elf, size_t n, const char* sym_name,
                   const char* str_name, ImageData* img) {
  if (n < 64) {
    return;
  }
  uint64_t shoff = ru64(elf + 40);
  uint16_t shentsize = ru16(elf + 58);
  uint16_t shnum = ru16(elf + 60);
  Section sym = section_by_name(elf, n, sym_name);
  if (sym.data == nullptr) {
    return;
  }
  Section str = section_by_name(elf, n, str_name);
  const uint8_t* sym_hdr = nullptr;
  for (uint16_t i = 0; i < shnum && shentsize >= 64; i++) {
    const uint8_t* sh = elf + shoff + static_cast<uint64_t>(i) * shentsize;
    uint64_t off = ru64(sh + 24);
    if (elf + off == sym.data) {
      sym_hdr = sh;
      break;
    }
  }
  uint64_t entsize = sym_hdr != nullptr ? ru64(sym_hdr + 56) : 24;
  if (entsize < 24 || str.data == nullptr) {
    return;
  }
  size_t count = sym.size / static_cast<size_t>(entsize);
  for (size_t i = 0; i < count; i++) {
    const uint8_t* s = sym.data + i * static_cast<size_t>(entsize);
    uint32_t name = ru32(s);
    uint8_t info = s[4];
    uint16_t shndx = ru16(s + 6);
    if (shndx == 0 || name >= str.size) {
      continue;
    }
    const char* nm = reinterpret_cast<const char*>(str.data + name);
    if (nm[0] == '\0') {
      continue;
    }
    Symbol sym_out;
    sym_out.linkage = nm;
    sym_out.name = demangle(sym_out.linkage);
    sym_out.value = ru64(s + 8);
    sym_out.size = ru64(s + 16);
    uint8_t type = info & 0xf;
    if (type > 2 || sym_out.linkage[0] == '$') {
      continue;  // sections, files and mapping symbols
    }
    sym_out.func = type == 2;
    img->syms.push_back(std::move(sym_out));
  }
}

// Names the stubs that calls into shared libraries go through. The linker
// gives them no symbols, but their order is that of .rela.plt: a 32-byte
// resolver stub, then 16 bytes for each relocation's symbol. A stub is
// "exit@plt", and being a function symbol it gets a frame in a backtrace.
void parse_plt(const uint8_t* elf, size_t n, ImageData* img) {
  constexpr uint64_t kHeader = 32;
  constexpr uint64_t kStub = 16;
  constexpr size_t kRela = 24;
  constexpr size_t kSym = 24;
  Section plt = section_by_name(elf, n, ".plt");
  Section rela = section_by_name(elf, n, ".rela.plt");
  Section dynsym = section_by_name(elf, n, ".dynsym");
  Section dynstr = section_by_name(elf, n, ".dynstr");
  if (plt.addr == 0 || plt.size < kHeader || rela.data == nullptr ||
      dynsym.data == nullptr || dynstr.data == nullptr) {
    return;
  }
  size_t count = std::min(rela.size / kRela,
                          static_cast<size_t>((plt.size - kHeader) / kStub));
  for (size_t i = 0; i < count; i++) {
    uint64_t index = ru64(rela.data + i * kRela + 8) >> 32;
    if (index == 0 || (index + 1) * kSym > dynsym.size) {
      continue;
    }
    std::string linkage = str_at(dynstr, ru32(dynsym.data + index * kSym));
    if (linkage.empty()) {
      continue;
    }
    Symbol stub;
    stub.name = demangle(linkage) + "@plt";
    stub.linkage = linkage + "@plt";
    stub.value = plt.addr + kHeader + i * kStub;
    stub.size = kStub;
    stub.func = true;
    img->syms.push_back(std::move(stub));
  }
}

void parse_load_bias(const uint8_t* elf, size_t n, ImageData* img) {
  uint16_t type = ru16(elf + 16);
  img->is_dyn = type == 3;
  uint64_t phoff = ru64(elf + 32);
  uint16_t phentsize = ru16(elf + 54);
  uint16_t phnum = ru16(elf + 56);
  if (phentsize < 56 || phoff + static_cast<uint64_t>(phnum) * phentsize > n) {
    return;
  }
  for (uint16_t i = 0; i < phnum; i++) {
    const uint8_t* ph = elf + phoff + static_cast<uint64_t>(i) * phentsize;
    if (ru32(ph) == 1 && (ru32(ph + 4) & 1) != 0) {
      uint64_t end = ru64(ph + 16) + ru64(ph + 40);
      if (end > img->text_end) {
        img->text_end = end;
      }
    }
  }
  for (uint16_t i = 0; i < phnum; i++) {
    const uint8_t* ph = elf + phoff + static_cast<uint64_t>(i) * phentsize;
    uint32_t ptype = ru32(ph);
    uint32_t flags = ru32(ph + 4);
    if (ptype == 1 && (flags & 1) != 0) {
      img->load_vaddr = ru64(ph + 16);
      return;
    }
  }
  for (uint16_t i = 0; i < phnum; i++) {
    const uint8_t* ph = elf + phoff + static_cast<uint64_t>(i) * phentsize;
    if (ru32(ph) == 1) {
      img->load_vaddr = ru64(ph + 16);
      return;
    }
  }
}

// Type DIEs were appended in .debug_info order, so |die| is sorted.
int type_index_of(const ImageData& d, uint64_t ref) {
  if (ref == 0) {
    return -1;
  }
  auto it = std::lower_bound(
      d.types.begin(), d.types.end(), ref,
      [](const Type& t, uint64_t want) { return t.die < want; });
  if (it == d.types.end() || it->die != ref) {
    return -1;
  }
  return static_cast<int>(it - d.types.begin());
}

void finish(ImageData* d) {
  for (Type& t : d->types) {
    t.target = type_index_of(*d, t.target_ref);
    for (Member& m : t.members) {
      m.type = type_index_of(*d, m.type_ref);
    }
    if (t.kind == TypeKind::Struct) {
      // Member functions are described as members of subroutine type.
      // Those types are not kept, so such a member resolves to nothing.
      std::erase_if(t.members, [](const Member& m) {
        return m.type < 0 && m.type_ref != 0;
      });
    }
  }
  for (Variable& v : d->vars) {
    v.type = type_index_of(*d, v.type_ref);
  }
  // A function dropped at link time keeps a DIE with a stale address.
  std::erase_if(d->funcs, [&](const Function& f) {
    return f.lo < d->load_vaddr || f.hi <= f.lo;
  });
  std::sort(d->funcs.begin(), d->funcs.end(),
            [](const Function& a, const Function& b) {
              return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi;
            });
  d->funcs.erase(std::unique(d->funcs.begin(), d->funcs.end(),
                             [](const Function& a, const Function& b) {
                               return a.lo == b.lo && a.hi == b.hi;
                             }),
                 d->funcs.end());
  std::sort(d->lines.begin(), d->lines.end(),
            [](const LineEntry& a, const LineEntry& b) {
              return a.addr != b.addr ? a.addr < b.addr : a.line < b.line;
            });
  for (uint32_t i = 0; i < d->syms.size(); i++) {
    if (d->syms[i].func) {
      d->func_syms.push_back(i);
    }
  }
  std::sort(d->func_syms.begin(), d->func_syms.end(),
            [&](uint32_t a, uint32_t b) {
              return d->syms[a].value < d->syms[b].value;
            });
}

bool load_bytes(const uint8_t* elf, size_t n, ImageData* img) {
  const Isa& isa = Isa::native();
  if (n < 64 || memcmp(elf, "\x7f""ELF", 4) != 0 || elf[4] != 2 || elf[5] != 1 ||
      ru16(elf + 18) != isa.elf_machine()) {
    img->error = "not an " + std::string(isa.name()) + " ELF";
    return false;
  }
  img->intern_file(std::string());
  parse_load_bias(elf, n, img);
  parse_symbols(elf, n, ".symtab", ".strtab", img);
  if (img->syms.empty()) {
    parse_symbols(elf, n, ".dynsym", ".dynstr", img);
  }
  parse_plt(elf, n, img);
  Section info = section_by_name(elf, n, ".debug_info");
  Section abbrev = section_by_name(elf, n, ".debug_abbrev");
  Section str = section_by_name(elf, n, ".debug_str");
  Section loc = section_by_name(elf, n, ".debug_loc");
  Section line = section_by_name(elf, n, ".debug_line");
  std::string comp_dir;
  parse_info(info, abbrev, str, loc, img, &comp_dir);
  parse_lines(line, comp_dir, img);
  finish(img);
  return true;
}

// Skips one <type>, <template-args> or expression in a mangled name. Only
// the nesting has to be right: identifiers are length-prefixed, so a letter
// inside one is never taken for a bracket.
bool skip_mangled_group(std::string_view s, size_t* at) {
  int depth = 0;
  size_t i = *at;
  do {
    if (i >= s.size()) {
      return false;
    }
    char ch = s[i];
    if (ch >= '0' && ch <= '9') {
      size_t len = 0;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        len = len * 10 + static_cast<size_t>(s[i] - '0');
        i++;
      }
      if (len > s.size() - i) {
        return false;
      }
      i += len;
      continue;
    }
    i++;
    if (ch == 'N' || ch == 'I' || ch == 'L' || ch == 'X' || ch == 'F') {
      depth++;
    } else if (ch == 'E') {
      depth--;
    }
  } while (depth > 0);
  *at = i;
  return true;
}

struct OperatorName {
  char code[3];
  const char* text;
};

constexpr OperatorName kOperators[] = {
    {"nw", "new"}, {"na", "new[]"}, {"dl", "delete"}, {"da", "delete[]"},
    {"pl", "+"},   {"mi", "-"},     {"ml", "*"},      {"dv", "/"},
    {"rm", "%"},   {"an", "&"},     {"or", "|"},      {"eo", "^"},
    {"aS", "="},   {"pL", "+="},    {"mI", "-="},     {"mL", "*="},
    {"dV", "/="},  {"ls", "<<"},    {"rs", ">>"},     {"eq", "=="},
    {"ne", "!="},  {"lt", "<"},     {"gt", ">"},      {"le", "<="},
    {"ge", ">="},  {"ss", "<=>"},   {"nt", "!"},      {"aa", "&&"},
    {"oo", "||"},  {"pp", "++"},    {"mm", "--"},     {"cl", "()"},
    {"ix", "[]"},  {"pt", "->"},    {"de", "*"},      {"ad", "&"},
    {"ng", "-"},   {"co", "~"},     {"cm", ","},
};

}  // namespace

std::string demangle(std::string_view s) {
  std::string raw(s);
  if (!s.starts_with("_Z")) {
    return raw;
  }
  size_t i = 2;
  bool nested = false;
  if (i < s.size() && s[i] == 'N') {
    nested = true;
    i++;
    while (i < s.size() && (s[i] == 'K' || s[i] == 'V' || s[i] == 'r')) {
      i++;
    }
  }
  std::string out;
  std::string last;
  auto add = [&](std::string part) {
    if (part.starts_with("__anonymous_namespace")) {
      return;
    }
    if (!out.empty()) {
      out += "::";
    }
    out += part;
    last = std::move(part);
  };
  for (;;) {
    if (i >= s.size()) {
      return nested ? raw : out;
    }
    char ch = s[i];
    if (ch >= '0' && ch <= '9') {
      size_t len = 0;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        len = len * 10 + static_cast<size_t>(s[i] - '0');
        i++;
      }
      if (len == 0 || len > s.size() - i) {
        return raw;
      }
      add(std::string(s.substr(i, len)));
      i += len;
    } else if (ch == 'S' && i + 1 < s.size() && s[i + 1] == 't') {
      add("std");
      i += 2;
    } else if (ch == 'I') {
      if (!skip_mangled_group(s, &i)) {
        return raw;
      }
    } else if ((ch == 'C' || ch == 'D') && i + 1 < s.size() &&
               s[i + 1] >= '0' && s[i + 1] <= '5' && !last.empty()) {
      add(ch == 'C' ? last : "~" + last);
      i += 2;
    } else if (ch == 'E' && nested) {
      break;
    } else if (ch >= 'a' && ch <= 'z' && i + 1 < s.size()) {
      const char* text = nullptr;
      for (const OperatorName& op : kOperators) {
        if (op.code[0] == ch && op.code[1] == s[i + 1]) {
          text = op.text;
          break;
        }
      }
      if (text == nullptr) {
        return out.empty() || nested ? raw : out;
      }
      add(std::string("operator") + text);
      i += 2;
    } else {
      // Past an unnested name come the parameter types.
      return out.empty() || nested ? raw : out;
    }
    if (!nested && !out.empty() && (i >= s.size() || s[i] != 'I')) {
      break;
    }
  }
  return out.empty() ? raw : out;
}

std::string_view base_name(std::string_view path) {
  size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool path_ends_with(std::string_view path, std::string_view suffix) {
  if (suffix.empty() || !path.ends_with(suffix)) {
    return false;
  }
  if (path.size() == suffix.size() || suffix.front() == '/') {
    return true;
  }
  return path[path.size() - suffix.size() - 1] == '/';
}

Result<Image> Image::load(const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return fail_errno(path);
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[4096];
  for (;;) {
    ssize_t n = read(fd, tmp, sizeof(tmp));
    if (n < 0) {
      auto err = fail_errno(path);
      close(fd);
      return err;
    }
    if (n == 0) {
      break;
    }
    buf.insert(buf.end(), tmp, tmp + n);
  }
  close(fd);
  Image image;
  image.path_ = path;
  if (!load_bytes(buf.data(), buf.size(), &image.d_)) {
    return fail("{}: {}", path, image.d_.error);
  }
  return image;
}

const std::string& Image::file_name(uint32_t index) const {
  static const std::string empty;
  return index < d_.files.size() ? d_.files[index] : empty;
}

const Type* Image::type(int index) const {
  if (index < 0 || static_cast<size_t>(index) >= d_.types.size()) {
    return nullptr;
  }
  return &d_.types[static_cast<size_t>(index)];
}

int Image::strip_type(int index) const {
  for (int hops = 0; hops < 32; hops++) {
    const Type* t = type(index);
    if (t == nullptr) {
      return -1;
    }
    if (t->kind != TypeKind::Typedef && t->kind != TypeKind::Const &&
        t->kind != TypeKind::Volatile) {
      return index;
    }
    index = t->target;
  }
  return -1;
}

std::string Image::type_name(int index) const {
  std::string suffix;
  std::string prefix;
  for (int hops = 0; hops < 32; hops++) {
    const Type* t = type(index);
    if (t == nullptr) {
      return prefix + "void" + suffix;
    }
    switch (t->kind) {
      case TypeKind::Pointer:
        suffix = " *" + suffix;
        break;
      case TypeKind::Reference:
        suffix = " &" + suffix;
        break;
      case TypeKind::Array:
        suffix = std::format("[{}]", t->count) + suffix;
        break;
      case TypeKind::Const:
        prefix += "const ";
        break;
      case TypeKind::Volatile:
        prefix += "volatile ";
        break;
      default:
        return prefix + (t->name.empty() ? "<unnamed>" : t->name) + suffix;
    }
    index = t->target;
  }
  return prefix + "?" + suffix;
}

uint32_t Image::type_size(int index) const {
  const Type* t = type(strip_type(index));
  if (t == nullptr) {
    return 0;
  }
  if (t->kind == TypeKind::Array && t->size == 0) {
    return t->count * type_size(t->target);
  }
  return t->size;
}

int Image::find_type(std::string_view name) const {
  int declaration = -1;
  for (size_t i = 0; i < d_.types.size(); i++) {
    const Type& t = d_.types[i];
    if (t.name != name || t.kind == TypeKind::Const ||
        t.kind == TypeKind::Volatile || t.kind == TypeKind::Pointer ||
        t.kind == TypeKind::Reference || t.kind == TypeKind::Array) {
      continue;
    }
    // Prefer a complete type over a forward declaration of the same name.
    if (t.kind != TypeKind::Struct || t.size != 0) {
      return static_cast<int>(i);
    }
    if (declaration < 0) {
      declaration = static_cast<int>(i);
    }
  }
  return declaration;
}

const Symbol* Image::find_symbol(std::string_view name) const {
  const Symbol* other = nullptr;
  for (const Symbol& s : d_.syms) {
    if (s.name == name || s.linkage == name) {
      if (s.func) {
        return &s;
      }
      if (other == nullptr) {
        other = &s;
      }
    }
  }
  return other;
}

const Function* Image::find_function(std::string_view name) const {
  for (const Function& f : d_.funcs) {
    if (f.name == name) {
      return &f;
    }
  }
  return nullptr;
}

Result<uint64_t> Image::address_of(std::string_view name) const {
  if (const Symbol* s = find_symbol(name)) {
    return s->value;
  }
  if (const Function* f = find_function(name)) {
    return f->lo;
  }
  return fail("no symbol \"{}\" in {}", name, base_name(path_));
}

const Function* Image::function_at(uint64_t addr) const {
  auto it = std::upper_bound(
      d_.funcs.begin(), d_.funcs.end(), addr,
      [](uint64_t a, const Function& f) { return a < f.lo; });
  // Ranges do not nest, but a stale duplicate can sit just before the one
  // that covers |addr|.
  for (int back = 0; back < 4 && it != d_.funcs.begin(); back++) {
    --it;
    if (addr >= it->lo && addr < it->hi) {
      return &*it;
    }
  }
  return nullptr;
}

const Symbol* Image::symbol_at(uint64_t addr) const {
  // A sizeless last symbol would otherwise claim every higher address,
  // the shared libraries' included.
  if (d_.text_end != 0 && addr >= d_.text_end) {
    return nullptr;
  }
  auto it = std::upper_bound(
      d_.func_syms.begin(), d_.func_syms.end(), addr,
      [&](uint64_t a, uint32_t i) { return a < d_.syms[i].value; });
  if (it == d_.func_syms.begin()) {
    return nullptr;
  }
  const Symbol& s = d_.syms[*--it];
  if (s.size != 0 && addr >= s.value + s.size) {
    return nullptr;
  }
  return &s;
}

const LineEntry* Image::line_at(uint64_t addr) const {
  auto it = std::upper_bound(
      d_.lines.begin(), d_.lines.end(), addr,
      [](uint64_t a, const LineEntry& e) { return a < e.addr; });
  const LineEntry* row = nullptr;
  if (it != d_.lines.begin()) {
    row = &*(it - 1);
    if (row->line == 0) {
      row = nullptr;
    }
  }
  uint64_t start = function_start(addr);
  if (start != 0 && (row == nullptr || row->addr < start)) {
    // In the prologue, which has no row of its own: the function's first
    // row is the nearest truth. The next row counts only if it is this
    // function's; code with no line information at all (crt0) would
    // otherwise borrow the first line of whatever follows it.
    if (it != d_.lines.end() && it->line != 0 &&
        function_start(it->addr) == start) {
      return &*it;
    }
    return nullptr;
  }
  return row;
}

std::string Image::name_at(uint64_t addr) const {
  // The symbol carries the qualified name; DWARF only the last component.
  if (const Symbol* s = symbol_at(addr)) {
    return s->name;
  }
  if (const Function* f = function_at(addr)) {
    return f->name;
  }
  return {};
}

uint64_t Image::function_start(uint64_t addr) const {
  if (const Function* f = function_at(addr)) {
    return f->lo;
  }
  if (const Symbol* s = symbol_at(addr)) {
    return s->value;
  }
  return 0;
}

const Variable* Image::variable_at(std::string_view name, uint64_t pc) const {
  const Variable* best = nullptr;
  uint64_t best_span = ~0ull;
  for (const Variable& v : d_.vars) {
    if (v.name != name || pc < v.lo || pc >= v.hi) {
      continue;
    }
    uint64_t span = v.hi - v.lo;
    // Among equal scopes a located entry beats "no location".
    if (best == nullptr || span < best_span ||
        (span == best_span && best->kind == LocKind::None)) {
      best = &v;
      best_span = span;
    }
  }
  return best;
}

uint64_t Image::after_prologue(uint64_t entry) const {
  auto it = std::lower_bound(
      d_.lines.begin(), d_.lines.end(), entry,
      [](const LineEntry& e, uint64_t a) { return e.addr < a; });
  while (it != d_.lines.end() && it->line == 0) {
    ++it;
  }
  // The first row at or after the entry, if it is still in this function.
  uint64_t start = function_start(entry);
  if (it == d_.lines.end() || start == 0 || function_start(it->addr) != start) {
    return entry;
  }
  return it->addr;
}

std::vector<uint64_t> Image::addresses_for_line(std::string_view file,
                                                int line) const {
  std::vector<uint64_t> out;
  bool in_run = false;
  for (const LineEntry& e : d_.lines) {
    bool match = e.line == line &&
                 (file.empty() || path_ends_with(file_name(e.file), file));
    if (match && !in_run) {
      // One breakpoint per function is enough for a line.
      uint64_t start = function_start(e.addr);
      bool seen = false;
      for (uint64_t a : out) {
        if (start != 0 && function_start(a) == start) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        out.push_back(e.addr);
      }
    }
    in_run = match;
  }
  return out;
}

}  // namespace davedb
