// SPDX-License-Identifier: Apache-2.0

#include "expr.h"

#include "debugger.h"

#include <cstring>

namespace davedb {

namespace {

enum class Op : uint8_t {
  LogOr,
  LogAnd,
  BitOr,
  BitXor,
  BitAnd,
  Eq,
  Ne,
  Lt,
  Gt,
  Le,
  Ge,
  Shl,
  Shr,
  Add,
  Sub,
  Mul,
  Div,
  Mod,
};

struct BinaryOp {
  std::string_view text;
  int precedence;  // higher binds tighter
  Op op;
};

// The binary operators and their precedence. A two-character operator
// comes before the one-character operator it starts with.
constexpr BinaryOp kBinaryOps[] = {
    {"||", 1, Op::LogOr}, {"&&", 2, Op::LogAnd}, {"|", 3, Op::BitOr},
    {"^", 4, Op::BitXor}, {"&", 5, Op::BitAnd},  {"==", 6, Op::Eq},
    {"!=", 6, Op::Ne},    {"<<", 8, Op::Shl},    {">>", 8, Op::Shr},
    {"<=", 7, Op::Le},    {">=", 7, Op::Ge},     {"<", 7, Op::Lt},
    {">", 7, Op::Gt},     {"+", 9, Op::Add},     {"-", 9, Op::Sub},
    {"*", 10, Op::Mul},   {"/", 10, Op::Div},    {"%", 10, Op::Mod},
};

bool ident_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool ident_char(char c) { return ident_start(c) || (c >= '0' && c <= '9'); }

std::string quote_char(uint8_t c) {
  switch (c) {
    case 0:
      return "\\0";
    case '\n':
      return "\\n";
    case '\t':
      return "\\t";
    case '\r':
      return "\\r";
    case '\\':
      return "\\\\";
    default:
      break;
  }
  if (c < 0x20 || c >= 0x7f) {
    return std::format("\\{:03o}", c);
  }
  return std::string(1, static_cast<char>(c));
}

std::string quote_string(std::string_view s) {
  std::string out = "\"";
  for (char c : s) {
    out += c == '"' ? "\\\"" : quote_char(static_cast<uint8_t>(c));
  }
  out += "\"";
  return out;
}

uint64_t mask_to(uint64_t bits, uint32_t size) {
  return size >= 8 ? bits : bits & ((1ull << (size * 8)) - 1);
}

int64_t sign_extend(uint64_t bits, uint32_t size) {
  if (size >= 8) {
    return static_cast<int64_t>(bits);
  }
  uint64_t m = mask_to(bits, size);
  if ((m >> (size * 8 - 1)) != 0) {
    m |= ~0ull << (size * 8);
  }
  return static_cast<int64_t>(m);
}

}  // namespace

int register_number(std::string_view name, bool* narrow) {
  *narrow = false;
  if (name == "sp") {
    return kRegSp;
  }
  if (name == "pc") {
    return kRegPc;
  }
  if (name == "fp") {
    return kFramePointer;
  }
  if (name == "lr") {
    return kLinkRegister;
  }
  if (name == "pstate" || name == "cpsr") {
    return kRegPstate;
  }
  if (name.size() >= 2 && name.size() <= 3 &&
      (name[0] == 'x' || name[0] == 'w')) {
    int n = 0;
    for (char c : name.substr(1)) {
      if (c < '0' || c > '9') {
        return -1;
      }
      n = n * 10 + (c - '0');
    }
    if (n > 30 || (name.size() == 3 && name[1] == '0')) {
      return -1;
    }
    *narrow = name[0] == 'w';
    return n;
  }
  return -1;
}

std::string register_name(int number) {
  switch (number) {
    case kRegSp:
      return "sp";
    case kRegPc:
      return "pc";
    case kRegPstate:
      return "pstate";
    default:
      return std::format("x{}", number);
  }
}

// One expression, parsed and evaluated in a single pass over the text.
class ExprParser {
 public:
  ExprParser(Debugger& dbg, Evaluator& eval, std::string_view text)
      : dbg_(dbg), eval_(eval), text_(text) {}

  Result<Value> run() {
    auto v = assignment();
    if (!v) {
      return v;
    }
    skip_space();
    if (at_ < text_.size()) {
      return fail("Unexpected \"{}\" in expression.", text_.substr(at_));
    }
    return v;
  }

 private:
  using R = Result<Value>;

  const Image* image() const {
    return dbg_.has_program() ? &dbg_.image() : nullptr;
  }

  void skip_space() {
    while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\t')) {
      at_++;
    }
  }

  bool eat(std::string_view token) {
    skip_space();
    if (text_.substr(at_).starts_with(token)) {
      at_ += token.size();
      return true;
    }
    return false;
  }

  char peek() {
    skip_space();
    return at_ < text_.size() ? text_[at_] : '\0';
  }

  std::string_view identifier() {
    size_t start = at_;
    while (at_ < text_.size() && ident_char(text_[at_])) {
      at_++;
    }
    return text_.substr(start, at_ - start);
  }

  // --- Types of values -----------------------------------------------------

  TypeKind kind(const Value& v) const {
    if (v.stars > 0) {
      return TypeKind::Pointer;
    }
    const Image* img = image();
    const Type* t = img != nullptr ? img->type(img->strip_type(v.type))
                                   : nullptr;
    return t != nullptr ? t->kind : TypeKind::Signed;
  }

  const Type* stripped(const Value& v) const {
    const Image* img = image();
    return img != nullptr && v.stars == 0 ? img->type(img->strip_type(v.type))
                                          : nullptr;
  }

  bool is_unsigned(const Value& v) const {
    TypeKind k = kind(v);
    return k == TypeKind::Pointer ||
           (k == TypeKind::Unsigned && eval_.size_of(v) >= 8);
  }

  // An array used as a value is a pointer to its first element.
  Value decay(Value v) const {
    const Type* t = stripped(v);
    if (t != nullptr && t->kind == TypeKind::Array) {
      Value p;
      p.type = t->target;
      p.stars = 1;
      p.bits = v.addr;
      return p;
    }
    return v;
  }

  Status require_scalar(const Value& v) const {
    TypeKind k = kind(v);
    if (k == TypeKind::Struct) {
      return fail("A struct cannot be used in arithmetic.");
    }
    if (k == TypeKind::Float) {
      return fail("Floating-point arithmetic is not supported.");
    }
    return {};
  }

  // Size of what a pointer value points at, for scaling.
  uint32_t pointee_size(const Value& p) const {
    Value target;
    if (p.stars > 0) {
      target.type = p.type;
      target.stars = p.stars - 1;
    } else if (const Type* t = stripped(p)) {
      target.type = t->target;
    }
    uint32_t size = eval_.size_of(target);
    // void * and untyped pointers step by bytes.
    return (target.type < 0 && target.stars == 0) || size == 0 ? 1 : size;
  }

  R dereference(Value v) {
    v = decay(v);
    if (v.stars > 0) {
      return eval_.load(v.bits, v.type, v.stars - 1);
    }
    const Type* t = stripped(v);
    if (t != nullptr && t->kind == TypeKind::Pointer) {
      return eval_.load(v.bits, t->target, 0);
    }
    if (v.type < 0) {
      return eval_.load(v.bits, -1, 0);  // "*0x1000": a 64-bit word
    }
    return fail("Attempt to take contents of a non-pointer value.");
  }

  // --- Grammar -------------------------------------------------------------

  R assignment() {
    convenience_.clear();
    auto lhs = binary(1);
    if (!lhs) {
      return lhs;
    }
    skip_space();
    if (at_ >= text_.size() || text_[at_] != '=' ||
        text_.substr(at_).starts_with("==")) {
      return lhs;
    }
    at_++;
    std::string name = std::move(convenience_);
    auto rhs = assignment();
    if (!rhs) {
      return rhs;
    }
    if (!name.empty()) {
      Value copy = decay(*rhs);
      copy.place = Value::Place::None;
      dbg_.convenience()[name] = copy;
      return copy;
    }
    if (lhs->place == Value::Place::None) {
      return fail("Left operand of assignment is not an lvalue.");
    }
    if (auto ok = require_scalar(*rhs); !ok) {
      return std::unexpected(ok.error());
    }
    if (auto ok = eval_.store(*lhs, decay(*rhs).bits); !ok) {
      return std::unexpected(ok.error());
    }
    // Read it back: the stored value is what fits the destination.
    if (lhs->place == Value::Place::Memory) {
      return eval_.load(lhs->addr, lhs->type, lhs->stars);
    }
    lhs->bits = lhs->narrow ? decay(*rhs).bits & 0xffffffffu
                            : decay(*rhs).bits;
    return lhs;
  }

  const BinaryOp* peek_binary() {
    skip_space();
    std::string_view rest = text_.substr(at_);
    for (const BinaryOp& op : kBinaryOps) {
      if (rest.starts_with(op.text)) {
        return &op;
      }
    }
    return nullptr;
  }

  R binary(int min_precedence) {
    auto lhs = unary();
    if (!lhs) {
      return lhs;
    }
    for (;;) {
      const BinaryOp* op = peek_binary();
      if (op == nullptr || op->precedence < min_precedence) {
        return lhs;
      }
      at_ += op->text.size();
      auto rhs = binary(op->precedence + 1);
      if (!rhs) {
        return rhs;
      }
      convenience_.clear();
      lhs = apply(op->op, *lhs, *rhs);
      if (!lhs) {
        return lhs;
      }
    }
  }

  R apply(Op op, Value a, Value b) {
    a = decay(a);
    b = decay(b);
    if (auto ok = require_scalar(a); !ok) {
      return std::unexpected(ok.error());
    }
    if (auto ok = require_scalar(b); !ok) {
      return std::unexpected(ok.error());
    }
    bool a_ptr = kind(a) == TypeKind::Pointer;
    bool b_ptr = kind(b) == TypeKind::Pointer;
    if (a_ptr && !b_ptr && (op == Op::Add || op == Op::Sub)) {
      uint64_t step = b.bits * pointee_size(a);
      Value r = a;
      r.place = Value::Place::None;
      r.bits = op == Op::Add ? a.bits + step : a.bits - step;
      return r;
    }
    if (a_ptr && b_ptr && op == Op::Sub) {
      Value r;
      r.bits = static_cast<uint64_t>(static_cast<int64_t>(a.bits - b.bits) /
                                     static_cast<int64_t>(pointee_size(a)));
      return r;
    }
    bool uns = is_unsigned(a) || is_unsigned(b);
    uint64_t x = a.bits;
    uint64_t y = b.bits;
    int64_t sx = static_cast<int64_t>(x);
    int64_t sy = static_cast<int64_t>(y);
    Value r;
    switch (op) {
      case Op::LogOr:
        r.bits = (x != 0 || y != 0) ? 1 : 0;
        break;
      case Op::LogAnd:
        r.bits = (x != 0 && y != 0) ? 1 : 0;
        break;
      case Op::BitOr:
        r.bits = x | y;
        break;
      case Op::BitXor:
        r.bits = x ^ y;
        break;
      case Op::BitAnd:
        r.bits = x & y;
        break;
      case Op::Eq:
        r.bits = x == y ? 1 : 0;
        break;
      case Op::Ne:
        r.bits = x != y ? 1 : 0;
        break;
      case Op::Lt:
        r.bits = (uns ? x < y : sx < sy) ? 1 : 0;
        break;
      case Op::Gt:
        r.bits = (uns ? x > y : sx > sy) ? 1 : 0;
        break;
      case Op::Le:
        r.bits = (uns ? x <= y : sx <= sy) ? 1 : 0;
        break;
      case Op::Ge:
        r.bits = (uns ? x >= y : sx >= sy) ? 1 : 0;
        break;
      case Op::Shl:
        r.bits = y < 64 ? x << y : 0;
        break;
      case Op::Shr:
        r.bits = y >= 64 ? 0
                         : uns ? x >> y
                               : static_cast<uint64_t>(sx >> y);
        break;
      case Op::Add:
        r.bits = x + y;
        // An address moved by an offset is still an address.
        r.address = a.address != b.address;
        break;
      case Op::Sub:
        r.bits = x - y;
        r.address = a.address && !b.address;
        break;
      case Op::Mul:
        r.bits = x * y;
        break;
      case Op::Div:
      case Op::Mod:
        if (y == 0) {
          return fail("Division by zero.");
        }
        if (uns) {
          r.bits = op == Op::Div ? x / y : x % y;
        } else if (sy == -1) {
          r.bits = op == Op::Div ? static_cast<uint64_t>(0) - x : 0;
        } else {
          r.bits = static_cast<uint64_t>(op == Op::Div ? sx / sy : sx % sy);
        }
        break;
    }
    return r;
  }

  // "(int *)" and the like. Leaves |at_| alone when the parentheses do not
  // hold a type name.
  bool cast_type(int* type, int* stars) {
    const Image* img = image();
    if (img == nullptr) {
      return false;
    }
    size_t saved = at_;
    std::string name;
    for (;;) {
      skip_space();
      if (at_ >= text_.size() || !ident_start(text_[at_])) {
        break;
      }
      size_t word_start = at_;
      (void)identifier();
      while (text_.substr(at_).starts_with("::")) {
        at_ += 2;
        (void)identifier();
      }
      std::string_view word = text_.substr(word_start, at_ - word_start);
      if (name.empty() && (word == "struct" || word == "class" ||
                           word == "union" || word == "enum")) {
        continue;
      }
      if (!name.empty()) {
        name.push_back(' ');
      }
      name += word;
    }
    int levels = 0;
    while (eat("*")) {
      levels++;
    }
    int found = name.empty() ? -1 : img->find_type(name);
    if (found < 0 || !eat(")")) {
      at_ = saved;
      return false;
    }
    *type = found;
    *stars = levels;
    return true;
  }

  R unary() {
    char c = peek();
    if (c == '*') {
      at_++;
      auto v = unary();
      if (!v) {
        return v;
      }
      convenience_.clear();
      return dereference(*v);
    }
    if (c == '&' && !text_.substr(at_).starts_with("&&")) {
      at_++;
      auto v = unary();
      if (!v) {
        return v;
      }
      convenience_.clear();
      if (v->place != Value::Place::Memory) {
        return fail("Attempt to take the address of a value not in memory.");
      }
      Value p;
      p.type = v->type;
      p.stars = v->stars + 1;
      p.bits = v->addr;
      return p;
    }
    if (c == '-' || c == '~' || c == '!' || c == '+') {
      at_++;
      auto v = unary();
      if (!v) {
        return v;
      }
      convenience_.clear();
      Value a = decay(*v);
      if (auto ok = require_scalar(a); !ok) {
        return std::unexpected(ok.error());
      }
      Value r;
      r.bits = c == '-'   ? static_cast<uint64_t>(0) - a.bits
               : c == '~' ? ~a.bits
               : c == '!' ? (a.bits == 0 ? 1 : 0)
                          : a.bits;
      return r;
    }
    if (c == '(') {
      size_t open = at_;
      at_++;
      int type = -1;
      int stars = 0;
      if (cast_type(&type, &stars)) {
        auto v = unary();
        if (!v) {
          return v;
        }
        convenience_.clear();
        Value a = decay(*v);
        Value r;
        r.type = type;
        r.stars = stars;
        r.bits = a.bits;
        const Type* t = stripped(r);
        if (t != nullptr && (t->kind == TypeKind::Struct ||
                             t->kind == TypeKind::Array)) {
          return fail("Cannot cast to an aggregate type.");
        }
        uint32_t size = eval_.size_of(r);
        if (t != nullptr && t->kind == TypeKind::Signed) {
          r.bits = static_cast<uint64_t>(sign_extend(a.bits, size));
        } else {
          r.bits = mask_to(a.bits, size);
        }
        return r;
      }
      at_ = open;
    }
    return postfix();
  }

  R postfix() {
    auto v = primary();
    if (!v) {
      return v;
    }
    for (;;) {
      skip_space();
      if (eat("[")) {
        auto index = assignment();
        if (!index) {
          return index;
        }
        if (!eat("]")) {
          return fail("Missing \"]\" in expression.");
        }
        convenience_.clear();
        Value base = decay(*v);
        if (kind(base) != TypeKind::Pointer) {
          return fail("Cannot subscript something that is not an array or "
                      "pointer.");
        }
        Value at = base;
        at.bits = base.bits + decay(*index).bits * pointee_size(base);
        v = dereference(at);
      } else if (text_.substr(at_).starts_with("->") ||
                 (at_ < text_.size() && text_[at_] == '.')) {
        bool arrow = text_[at_] == '-';
        at_ += arrow ? 2 : 1;
        skip_space();
        std::string_view name = identifier();
        if (name.empty()) {
          return fail("A member name must follow \"{}\".", arrow ? "->" : ".");
        }
        convenience_.clear();
        Value object = *v;
        if (arrow || kind(object) == TypeKind::Pointer) {
          auto target = dereference(object);
          if (!target) {
            return target;
          }
          object = *target;
        }
        const Type* t = stripped(object);
        if (t == nullptr || t->kind != TypeKind::Struct ||
            object.place != Value::Place::Memory) {
          return fail("Attempt to extract member \"{}\" from a value that is "
                      "not a struct.",
                      name);
        }
        const Member* found = nullptr;
        for (const Member& m : t->members) {
          if (m.name == name) {
            found = &m;
            break;
          }
        }
        if (found == nullptr) {
          return fail("There is no member named {} in {}.", name,
                      eval_.type_name(object));
        }
        v = eval_.load(object.addr + static_cast<uint64_t>(found->offset),
                       found->type, 0);
      } else {
        return v;
      }
      if (!v) {
        return v;
      }
    }
  }

  R number() {
    size_t start = at_;
    int base = 10;
    if (text_.substr(at_).starts_with("0x") ||
        text_.substr(at_).starts_with("0X")) {
      base = 16;
      at_ += 2;
    } else if (text_.substr(at_).starts_with("0b")) {
      base = 2;
      at_ += 2;
    } else if (text_[at_] == '0' && at_ + 1 < text_.size() &&
               text_[at_ + 1] >= '0' && text_[at_ + 1] <= '7') {
      base = 8;
    }
    uint64_t value = 0;
    size_t digits = 0;
    for (; at_ < text_.size(); at_++, digits++) {
      char c = text_[at_];
      int d = c >= '0' && c <= '9'   ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                     : 99;
      if (d >= base) {
        break;
      }
      value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
    }
    if (digits == 0 || (at_ < text_.size() && ident_char(text_[at_]) &&
                        text_[at_] != 'u' && text_[at_] != 'U' &&
                        text_[at_] != 'l' && text_[at_] != 'L')) {
      return fail("Invalid number \"{}\".", text_.substr(start));
    }
    while (at_ < text_.size() && (text_[at_] == 'u' || text_[at_] == 'U' ||
                                  text_[at_] == 'l' || text_[at_] == 'L')) {
      at_++;
    }
    Value v;
    v.bits = value;
    return v;
  }

  R character() {
    at_++;  // the opening quote
    if (at_ >= text_.size()) {
      return fail("Unterminated character constant.");
    }
    uint64_t c = static_cast<uint8_t>(text_[at_++]);
    if (c == '\\' && at_ < text_.size()) {
      char e = text_[at_++];
      c = e == 'n'   ? '\n'
          : e == 't' ? '\t'
          : e == 'r' ? '\r'
          : e == '0' ? 0
                     : static_cast<uint8_t>(e);
    }
    if (at_ >= text_.size() || text_[at_] != '\'') {
      return fail("Unterminated character constant.");
    }
    at_++;
    Value v;
    v.bits = c;
    return v;
  }

  R dollar() {
    at_++;  // '$'
    // "$" and "$$" are the last and next-to-last history values, "$N" the
    // Nth.
    auto& history = dbg_.value_history();
    if (at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9') {
      size_t n = 0;
      while (at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9') {
        n = n * 10 + static_cast<size_t>(text_[at_++] - '0');
        if (n > 1000000) {
          break;
        }
      }
      if (n == 0 || n > history.size()) {
        return fail("History has no value ${}.", n);
      }
      return history[n - 1];
    }
    bool previous = at_ < text_.size() && text_[at_] == '$';
    if (previous) {
      at_++;
    }
    std::string_view name = identifier();
    if (name.empty()) {
      size_t back = previous ? 2 : 1;
      if (history.size() < back) {
        return fail("The value history is empty.");
      }
      return history[history.size() - back];
    }
    bool narrow = false;
    int reg = register_number(name, &narrow);
    if (reg < 0) {
      convenience_ = std::string(name);
      auto found = dbg_.convenience().find(name);
      if (found != dbg_.convenience().end()) {
        return found->second;
      }
      // Unset: usable as an assignment target, otherwise an error there.
      if (peek() == '=' && !text_.substr(at_).starts_with("==")) {
        return Value{};
      }
      convenience_.clear();
      return fail("Convenience variable ${} has no value.", name);
    }
    auto frame = dbg_.selected_frame();
    if (!frame) {
      return std::unexpected(frame.error());
    }
    Value v;
    v.narrow = narrow;
    v.address = name == "pc" || name == "sp" || name == "fp" || name == "lr";
    if (frame->level != 0) {
      // Only what the frame chain records is known for an outer frame.
      if (reg == kRegPc) {
        v.bits = frame->pc;
      } else if (reg == kFramePointer) {
        v.bits = frame->fp;
      } else {
        return fail("Register ${} is only known in frame 0.", name);
      }
      return v;
    }
    const Registers& regs = dbg_.inferior().regs();
    v.place = Value::Place::Register;
    v.reg = reg;
    v.bits = reg == kRegSp       ? regs.sp
             : reg == kRegPc     ? regs.pc
             : reg == kRegPstate ? regs.pstate
                                 : regs.regs[reg];
    if (narrow) {
      v.bits &= 0xffffffffu;
    }
    return v;
  }

  R primary() {
    convenience_.clear();
    char c = peek();
    if (c == '\0') {
      return fail("An expression is needed.");
    }
    if (c == '(') {
      at_++;
      auto v = assignment();
      if (!v) {
        return v;
      }
      if (!eat(")")) {
        return fail("Missing \")\" in expression.");
      }
      convenience_.clear();
      return v;
    }
    if (c >= '0' && c <= '9') {
      return number();
    }
    if (c == '\'') {
      return character();
    }
    if (c == '$') {
      return dollar();
    }
    if (!ident_start(c)) {
      return fail("Unexpected \"{}\" in expression.", text_.substr(at_));
    }
    size_t start = at_;
    (void)identifier();
    while (text_.substr(at_).starts_with("::")) {
      at_ += 2;
      if (identifier().empty()) {
        return fail("A name must follow \"::\".");
      }
    }
    std::string_view name = text_.substr(start, at_ - start);

    if (name == "sizeof") {
      int type = -1;
      int stars = 0;
      Value sized;
      if (peek() == '(') {
        size_t open = at_;
        at_++;
        if (cast_type(&type, &stars)) {
          sized.type = type;
          sized.stars = stars;
          Value v;
          v.bits = eval_.size_of(sized);
          return v;
        }
        at_ = open;
      }
      auto operand = unary();
      if (!operand) {
        return operand;
      }
      Value v;
      v.bits = eval_.size_of(*operand);
      return v;
    }

    const Image* img = image();
    if (img == nullptr) {
      return fail("No symbol table is loaded. Use \"file PROGRAM\".");
    }
    // A local of the selected frame, then a global.
    if (dbg_.live()) {
      auto frame = dbg_.selected_frame();
      if (!frame) {
        return std::unexpected(frame.error());
      }
      const Variable* var =
          img->variable_at(name, dbg_.to_file(frame->lookup_pc()));
      if (var != nullptr) {
        return dbg_.variable_value(*var, *frame);
      }
    }
    // A variable has no value without a process. Say so, rather than let
    // its symbol below turn it into a bare address.
    if (!dbg_.live() && img->variable_at(name, 0) != nullptr) {
      return fail("\"{}\" cannot be read: the program is not being run.",
                  name);
    }
    // A function or other symbol stands for its address.
    if (auto addr = img->address_of(name)) {
      Value v;
      v.bits = dbg_.live() ? dbg_.to_process(*addr) : *addr;
      v.address = true;
      return v;
    }
    return fail("No symbol \"{}\" in current context.", name);
  }

  Debugger& dbg_;
  Evaluator& eval_;
  std::string_view text_;
  size_t at_ = 0;
  // Name of the convenience variable the value just parsed came from,
  // while that value is still a bare "$name" and so can be assigned to.
  std::string convenience_;
};

Result<Value> Evaluator::evaluate(std::string_view text) {
  ExprParser parser(dbg_, *this, text);
  return parser.run();
}

uint32_t Evaluator::size_of(const Value& v) const {
  if (v.stars > 0 || v.type < 0 || !dbg_.has_program()) {
    return v.narrow ? 4 : 8;
  }
  uint32_t size = dbg_.image().type_size(v.type);
  return size == 0 ? 8 : size;
}

std::string Evaluator::type_name(const Value& v) const {
  std::string name = v.type < 0 || !dbg_.has_program()
                         ? std::string("long")
                         : dbg_.image().type_name(v.type);
  if (v.stars > 0) {
    name.push_back(' ');
    name.append(static_cast<size_t>(v.stars), '*');
  }
  return name;
}

Result<Value> Evaluator::load(uint64_t addr, int type, int stars) {
  Value v;
  v.type = type;
  v.stars = stars;
  v.place = Value::Place::Memory;
  v.addr = addr;
  const Type* t = nullptr;
  if (stars == 0 && type >= 0 && dbg_.has_program()) {
    t = dbg_.image().type(dbg_.image().strip_type(type));
  }
  if (t != nullptr &&
      (t->kind == TypeKind::Struct || t->kind == TypeKind::Array)) {
    return v;  // read member by member when used
  }
  if (t != nullptr && t->kind == TypeKind::Reference) {
    auto target = dbg_.inferior().read_value<uint64_t>(addr);
    if (!target) {
      return std::unexpected(target.error());
    }
    return load(*target, t->target, 0);
  }
  uint32_t size = size_of(v);
  if (size > 8) {
    size = 8;
  }
  uint64_t raw = 0;
  auto ok = dbg_.inferior().read(
      addr, std::span<uint8_t>(reinterpret_cast<uint8_t*>(&raw), size));
  if (!ok) {
    return std::unexpected(ok.error());
  }
  bool is_signed =
      t != nullptr &&
      (t->kind == TypeKind::Signed ||
       (t->kind == TypeKind::Char && !t->name.starts_with("unsigned")));
  v.bits = is_signed ? static_cast<uint64_t>(sign_extend(raw, size)) : raw;
  return v;
}

Status Evaluator::store(const Value& target, uint64_t bits) {
  if (target.place == Value::Place::Memory) {
    uint32_t size = size_of(target);
    if (size != 1 && size != 2 && size != 4 && size != 8) {
      return fail("Cannot assign to a value of {} bytes.", size);
    }
    return dbg_.inferior().write(
        target.addr,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&bits),
                                 size));
  }
  if (target.place == Value::Place::Register) {
    Registers regs = dbg_.inferior().regs();
    if (target.narrow) {
      bits &= 0xffffffffu;
    }
    if (target.reg == kRegSp) {
      regs.sp = bits;
    } else if (target.reg == kRegPc) {
      regs.pc = bits;
    } else if (target.reg == kRegPstate) {
      regs.pstate = bits;
    } else {
      regs.regs[target.reg] = bits;
    }
    return dbg_.inferior().set_regs(regs);
  }
  return fail("Left operand of assignment is not an lvalue.");
}

std::string Evaluator::format(const Value& v, char format) {
  return format_at(v, format, 0);
}

std::string Evaluator::format_at(const Value& v, char format, int depth) {
  const Image* img = dbg_.has_program() ? &dbg_.image() : nullptr;
  const Type* t = img != nullptr && v.stars == 0
                      ? img->type(img->strip_type(v.type))
                      : nullptr;
  TypeKind kind = v.stars > 0     ? TypeKind::Pointer
                  : t != nullptr ? t->kind
                                 : TypeKind::Signed;
  uint32_t size = size_of(v);
  size_t limit =
      static_cast<size_t>(dbg_.settings().number(SettingId::PrintElements));

  if (kind == TypeKind::Struct) {
    if (depth >= 3 || t->members.empty()) {
      return "{...}";
    }
    std::string out = "{";
    bool first = true;
    for (const Member& m : t->members) {
      if (!first) {
        out += ", ";
      }
      first = false;
      auto field = load(v.addr + static_cast<uint64_t>(m.offset), m.type, 0);
      out += m.name + " = ";
      out += field ? format_at(*field, format, depth + 1)
                   : "<" + field.error().message + ">";
    }
    return out + "}";
  }
  if (kind == TypeKind::Array) {
    const Type* element = img->type(img->strip_type(t->target));
    uint32_t step = img->type_size(t->target);
    if (step == 0) {
      return "{...}";
    }
    if (element != nullptr && element->kind == TypeKind::Char && format == 0) {
      auto text = dbg_.inferior().read_cstring(
          v.addr, std::min<size_t>(t->count != 0 ? t->count : limit, limit));
      return text ? quote_string(*text) : "<" + text.error().message + ">";
    }
    std::string out = "{";
    size_t count = t->count;
    for (size_t i = 0; i < count && i < limit; i++) {
      if (i != 0) {
        out += ", ";
      }
      auto item = load(v.addr + i * step, t->target, 0);
      out += item ? format_at(*item, format, depth + 1)
                  : "<" + item.error().message + ">";
      if (!item) {
        break;
      }
    }
    if (count > limit) {
      out += "...";
    }
    return out + "}";
  }

  uint64_t bits = v.bits;
  uint64_t masked = mask_to(bits, size);
  switch (format) {
    case 'x':
      return std::format("{:#x}", masked);
    case 'o':
      return std::format("{:#o}", masked);
    case 't':
      return std::format("{:b}", masked);
    case 'd':
      return std::format("{}", sign_extend(bits, size));
    case 'u':
      return std::format("{}", masked);
    case 'c':
      return std::format("{} '{}'", sign_extend(bits, 1),
                         quote_char(static_cast<uint8_t>(bits)));
    case 'a':
      return std::format("{:#x} <{}>", bits, dbg_.symbolize(bits));
    case 's': {
      auto text = dbg_.inferior().read_cstring(bits, limit);
      return text ? quote_string(*text) : "<" + text.error().message + ">";
    }
    default:
      break;
  }

  switch (kind) {
    case TypeKind::Pointer: {
      // What it points at decides how much more to say.
      const Type* target = nullptr;
      if (img != nullptr) {
        int target_type = v.stars == 1   ? v.type
                          : v.stars == 0 ? t->target
                                         : -1;
        target = img->type(img->strip_type(target_type));
      }
      if (target != nullptr && target->kind == TypeKind::Char && bits != 0) {
        auto text = dbg_.inferior().read_cstring(bits, limit);
        if (text) {
          return std::format("{:#x} {}", bits, quote_string(*text));
        }
      }
      std::string out = std::format("({}) {:#x}", type_name(v), bits);
      std::string symbol = dbg_.symbolize(bits);
      if (!symbol.starts_with("0x")) {
        out += " <" + symbol + ">";
      }
      return out;
    }
    case TypeKind::Bool:
      return bits == 0 ? "false" : bits == 1 ? "true" : std::format("{}", bits);
    case TypeKind::Char:
      return std::format("{} '{}'", static_cast<int64_t>(bits),
                         quote_char(static_cast<uint8_t>(bits)));
    case TypeKind::Enum:
      for (const Member& m : t->members) {
        if (static_cast<uint64_t>(m.offset) == bits) {
          return m.name;
        }
      }
      return std::format("{}", static_cast<int64_t>(bits));
    case TypeKind::Float:
      if (size == 4) {
        float f;
        uint32_t raw = static_cast<uint32_t>(bits);
        memcpy(&f, &raw, 4);
        return std::format("{}", f);
      }
      if (size == 8) {
        double d;
        memcpy(&d, &bits, 8);
        return std::format("{}", d);
      }
      return std::format("{:#x}", bits);
    case TypeKind::Unsigned:
    case TypeKind::Signed:
    default:
      break;
  }
  if (v.address && v.type < 0 && v.stars == 0) {
    std::string symbol = dbg_.symbolize(bits);
    return symbol.starts_with("0x") ? std::format("{:#x}", bits)
                                    : std::format("{:#x} <{}>", bits, symbol);
  }
  const std::string& radix = dbg_.settings().text(SettingId::OutputRadix);
  if (radix == "16") {
    return std::format("{:#x}", masked);
  }
  if (radix == "8") {
    return std::format("{:#o}", masked);
  }
  if (kind == TypeKind::Unsigned) {
    return std::format("{}", masked);
  }
  return std::format("{}", static_cast<int64_t>(bits));
}

}  // namespace davedb
