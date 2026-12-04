// SPDX-License-Identifier: Apache-2.0
// Reads the DWARF 4 that DaveCC emits: 32-bit .debug_info / .debug_line /
// .debug_abbrev / .debug_str / .debug_loc, plus the ELF symbol table.

#include "davedb_dwarf.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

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

constexpr uint16_t kTagFormal = 0x05;
constexpr uint16_t kTagSubprogram = 0x2e;
constexpr uint16_t kTagVariable = 0x34;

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

bool decode_loc(const uint8_t* b, size_t n, uint8_t addr_size, DbVar* var) {
  if (n == 1 && b[0] >= kOpReg0 && b[0] <= kOpReg31) {
    var->kind = kDbReg;
    var->reg = b[0] - kOpReg0;
    return true;
  }
  if (n >= 2 && b[0] == kOpFbreg) {
    Cursor c{b + 1, b + n, true};
    var->kind = kDbFbreg;
    var->offset = c.sleb();
    return c.ok && c.p == c.end;
  }
  if (n >= 2 && b[0] >= kOpBreg0 && b[0] <= kOpBreg31) {
    Cursor c{b + 1, b + n, true};
    var->kind = kDbBreg;
    var->reg = b[0] - kOpBreg0;
    var->offset = c.sleb();
    return c.ok && c.p == c.end;
  }
  if (n == static_cast<size_t>(1 + addr_size) && b[0] == kOpAddr &&
      addr_size == 8) {
    uint64_t addr;
    memcpy(&addr, b + 1, 8);
    var->kind = kDbAddr;
    var->offset = static_cast<int64_t>(addr);
    return true;
  }
  return false;
}

void add_loc_list(Section loc, uint64_t off, uint8_t addr_size,
                  const std::string& name, uint64_t fallback_lo,
                  uint64_t fallback_hi, std::vector<DbVar>* vars) {
  if (loc.data == nullptr || off >= loc.size || addr_size != 8) {
    return;
  }
  Cursor c{loc.data + off, loc.data + loc.size, true};
  uint64_t base = 0;
  while (c.ok && c.p + 16 <= c.end) {
    uint64_t begin = c.u64();
    uint64_t end = c.u64();
    if (!c.ok) {
      return;
    }
    if (begin == 0 && end == 0) {
      return;
    }
    if (begin == ~0ull) {
      base = end;
      continue;
    }
    uint16_t n = c.u16();
    if (!c.need(n)) {
      return;
    }
    DbVar var;
    var.name = name;
    var.lo = base + begin;
    var.hi = base + end;
    if (var.hi < var.lo) {
      var.lo = fallback_lo;
      var.hi = fallback_hi;
    }
    if (decode_loc(c.p, n, addr_size, &var)) {
      vars->push_back(std::move(var));
    }
    c.p += n;
  }
}

struct FuncRange {
  std::string name;
  uint64_t lo = 0;
  uint64_t hi = 0;
  bool valid = false;
};

void walk_dies(Cursor* c, const std::vector<Abbrev>& abbrevs, uint8_t addr_size,
               Section debug_str, Section debug_loc, FuncRange* enclosing,
               DbImage* img, std::string* comp_dir) {
  while (c->ok && c->p < c->end) {
    uint64_t code = c->uleb();
    if (!c->ok) {
      return;
    }
    if (code == 0) {
      return;
    }
    if (code >= abbrevs.size() ||
        (abbrevs[static_cast<size_t>(code)].tag == 0 &&
         abbrevs[static_cast<size_t>(code)].attrs.empty())) {
      c->ok = false;
      img->error = "bad abbreviation code";
      return;
    }
    const Abbrev& ab = abbrevs[static_cast<size_t>(code)];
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
    for (const Attr& attr : ab.attrs) {
      Value v;
      if (!read_form(c, attr.form, addr_size, debug_str, &v)) {
        img->error = "unknown DWARF form";
        return;
      }
      if (attr.name == kAtName) {
        name = std::move(v.str);
      } else if (attr.name == kAtCompDir && comp_dir != nullptr &&
                 comp_dir->empty()) {
        *comp_dir = v.str;
      } else if (attr.name == kAtLowPc) {
        low = v.num;
        have_low = true;
      } else if (attr.name == kAtHighPc) {
        high = v.num;
        have_high = true;
        high_is_offset = v.form != kFormAddr;
      } else if (attr.name == kAtLocation) {
        if (v.form == kFormExprloc || v.form == kFormBlock ||
            v.form == kFormBlock1 || v.form == kFormBlock2 ||
            v.form == kFormBlock4) {
          expr = std::move(v.block);
          have_expr = true;
        } else if (v.form == kFormSecOffset || v.form == kFormData4) {
          loc_off = v.num;
          have_loc_off = true;
        }
      }
    }
    FuncRange local;
    FuncRange* next = enclosing;
    if (ab.tag == kTagSubprogram && have_low && !name.empty()) {
      local.name = name;
      local.lo = low;
      local.hi = have_high ? (high_is_offset ? low + high : high) : low;
      local.valid = true;
      if (local.hi < local.lo) {
        local.hi = local.lo;
      }
      img->funcs.push_back(DbFunc{local.name, local.lo, local.hi});
      next = &local;
    }
    bool is_var = ab.tag == kTagVariable || ab.tag == kTagFormal;
    if (is_var && !name.empty()) {
      uint64_t lo = enclosing != nullptr && enclosing->valid ? enclosing->lo : 0;
      uint64_t hi =
          enclosing != nullptr && enclosing->valid ? enclosing->hi : ~0ull;
      if (have_expr) {
        DbVar var;
        var.name = name;
        var.lo = lo;
        var.hi = hi;
        if (decode_loc(expr.data(), expr.size(), addr_size, &var)) {
          img->vars.push_back(std::move(var));
        }
      } else if (have_loc_off) {
        add_loc_list(debug_loc, loc_off, addr_size, name, lo, hi, &img->vars);
      }
    }
    if (ab.children) {
      walk_dies(c, abbrevs, addr_size, debug_str, debug_loc, next, img,
                comp_dir);
    }
  }
}

void parse_info(Section info, Section abbrev, Section debug_str, Section loc,
                DbImage* img, std::string* comp_dir) {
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
    Cursor dies{c.p, unit_end, true};
    walk_dies(&dies, table, addr_size, debug_str, loc, nullptr, img, comp_dir);
    if (!dies.ok && img->error.empty()) {
      img->error = "truncated debug_info";
    }
    c.p = unit_end;
    (void)unit;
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

void parse_lines(Section line, const std::string& comp_dir, DbImage* img) {
  if (line.data == nullptr || line.size < 16) {
    return;
  }
  Cursor c{line.data, line.data + line.size, true};
  while (c.ok && c.p + 16 <= c.end) {
    uint32_t unit_len = c.u32();
    if (unit_len == 0xffffffffu || !c.ok) {
      return;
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
    std::vector<std::string> files;
    files.emplace_back();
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
      files.push_back(join_file(dirs, dir, name));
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
      DbLine row;
      row.addr = address;
      row.line = is_end ? 0 : lineno;
      if (!is_end && file > 0 &&
          static_cast<size_t>(file) < files.size()) {
        row.file = files[static_cast<size_t>(file)];
      }
      img->lines.push_back(std::move(row));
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
    return Section{elf + off, static_cast<size_t>(size)};
  }
  return {};
}

void parse_symbols(const uint8_t* elf, size_t n, const char* sym_name,
                   const char* str_name, DbImage* img) {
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
    DbSym sym_out;
    sym_out.name = nm;
    sym_out.value = ru64(s + 8);
    sym_out.size = ru64(s + 16);
    sym_out.func = (info & 0xf) == 2;
    img->syms.push_back(std::move(sym_out));
  }
}

void parse_load_bias(const uint8_t* elf, size_t n, DbImage* img) {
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

bool load_bytes(const uint8_t* elf, size_t n, DbImage* img) {
  if (n < 64 || memcmp(elf, "\x7f""ELF", 4) != 0 || elf[4] != 2 || elf[5] != 1 ||
      ru16(elf + 18) != 183) {
    img->error = "not an aarch64 ELF";
    return false;
  }
  parse_load_bias(elf, n, img);
  parse_symbols(elf, n, ".symtab", ".strtab", img);
  if (img->syms.empty()) {
    parse_symbols(elf, n, ".dynsym", ".dynstr", img);
  }
  Section info = section_by_name(elf, n, ".debug_info");
  Section abbrev = section_by_name(elf, n, ".debug_abbrev");
  Section str = section_by_name(elf, n, ".debug_str");
  Section loc = section_by_name(elf, n, ".debug_loc");
  Section line = section_by_name(elf, n, ".debug_line");
  std::string comp_dir;
  parse_info(info, abbrev, str, loc, img, &comp_dir);
  parse_lines(line, comp_dir, img);
  std::sort(img->lines.begin(), img->lines.end(),
            [](const DbLine& a, const DbLine& b) {
              if (a.addr != b.addr) {
                return a.addr < b.addr;
              }
              return a.line < b.line;
            });
  return img->error.empty() || !img->syms.empty() || !img->funcs.empty();
}

}  // namespace

bool db_load_image(const char* path, DbImage* out) {
  *out = DbImage{};
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    out->error = "open failed";
    return false;
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[4096];
  for (;;) {
    ssize_t n = read(fd, tmp, sizeof(tmp));
    if (n < 0) {
      close(fd);
      out->error = "read failed";
      return false;
    }
    if (n == 0) {
      break;
    }
    buf.insert(buf.end(), tmp, tmp + n);
  }
  close(fd);
  return load_bytes(buf.data(), buf.size(), out);
}

const DbSym* db_find_sym(const DbImage& img, const char* name) {
  const DbSym* other = nullptr;
  for (const DbSym& s : img.syms) {
    if (s.name == name) {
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

const DbFunc* db_func_at(const DbImage& img, uint64_t file_addr) {
  const DbFunc* best = nullptr;
  uint64_t best_span = ~0ull;
  for (const DbFunc& f : img.funcs) {
    if (file_addr < f.lo || file_addr >= f.hi) {
      continue;
    }
    uint64_t span = f.hi - f.lo;
    if (best == nullptr || span < best_span) {
      best = &f;
      best_span = span;
    }
  }
  return best;
}

const DbLine* db_line_at(const DbImage& img, uint64_t file_addr) {
  const DbLine* cur = nullptr;
  for (const DbLine& ln : img.lines) {
    if (ln.addr > file_addr) {
      break;
    }
    if (ln.line == 0) {
      cur = nullptr;
    } else {
      cur = &ln;
    }
  }
  return cur;
}

const DbSym* db_sym_at(const DbImage& img, uint64_t file_addr) {
  const DbSym* best = nullptr;
  for (const DbSym& s : img.syms) {
    if (!s.func || file_addr < s.value) {
      continue;
    }
    if (s.size != 0 && file_addr >= s.value + s.size) {
      continue;
    }
    if (best == nullptr || s.value > best->value) {
      best = &s;
    }
  }
  return best;
}

const DbVar* db_var_at(const DbImage& img, const char* name, uint64_t file_addr) {
  const DbVar* best = nullptr;
  uint64_t best_span = ~0ull;
  for (const DbVar& v : img.vars) {
    if (v.name != name || file_addr < v.lo || file_addr >= v.hi) {
      continue;
    }
    uint64_t span = v.hi - v.lo;
    if (best == nullptr || span < best_span) {
      best = &v;
      best_span = span;
    }
  }
  return best;
}

std::string db_name_at(const DbImage& img, uint64_t file_addr) {
  if (const DbFunc* f = db_func_at(img, file_addr)) {
    return f->name;
  }
  if (const DbSym* s = db_sym_at(img, file_addr)) {
    return s->name;
  }
  return {};
}
