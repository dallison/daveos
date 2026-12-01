#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Decode a common AArch64 integer load/store into a short mnemonic and the
 * GPRs it names. Covers unsigned-immediate, unscaled, pre/post-index,
 * register-offset, and LDP/STP. Other encodings leave |ok| false.
 */

struct DecodedLoadStore {
  char text[96];
  uint8_t regs[4];
  uint8_t nregs;
  bool uses_sp;
  bool ok;
};

inline void ls_note_reg(DecodedLoadStore* d, unsigned r) {
  if (r >= 31 || d->nregs >= 4) {
    return;
  }
  for (uint8_t i = 0; i < d->nregs; i++) {
    if (d->regs[i] == r) {
      return;
    }
  }
  d->regs[d->nregs++] = static_cast<uint8_t>(r);
}

struct LsBuf {
  char* data;
  size_t cap;
  size_t n;
};

inline void ls_put(LsBuf* b, const char* s) {
  while (*s != '\0' && b->n + 1 < b->cap) {
    b->data[b->n++] = *s++;
  }
  if (b->n < b->cap) {
    b->data[b->n] = '\0';
  }
}

inline void ls_reg(LsBuf* b, unsigned r, bool wide, bool sp_name) {
  if (r == 31) {
    ls_put(b, sp_name ? "sp" : (wide ? "xzr" : "wzr"));
    return;
  }
  ls_put(b, wide ? "x" : "w");
  char num[3];
  if (r >= 10) {
    num[0] = static_cast<char>('0' + r / 10);
    num[1] = static_cast<char>('0' + r % 10);
    num[2] = '\0';
  } else {
    num[0] = static_cast<char>('0' + r);
    num[1] = '\0';
  }
  ls_put(b, num);
}

inline void ls_imm(LsBuf* b, int64_t imm) {
  ls_put(b, "#");
  if (imm < 0) {
    ls_put(b, "-");
    imm = -imm;
  }
  if (imm == 0) {
    ls_put(b, "0");
    return;
  }
  char rev[24];
  size_t i = 0;
  while (imm > 0 && i < sizeof(rev)) {
    rev[i++] = static_cast<char>('0' + (imm % 10));
    imm /= 10;
  }
  while (i > 0) {
    char c[2] = {rev[--i], '\0'};
    ls_put(b, c);
  }
}

inline int64_t ls_sext(uint32_t value, unsigned bits) {
  uint32_t sign = 1u << (bits - 1);
  uint32_t mask = (1u << bits) - 1u;
  uint32_t field = value & mask;
  if ((field & sign) != 0) {
    return static_cast<int64_t>(field) - static_cast<int64_t>(1u << bits);
  }
  return static_cast<int64_t>(field);
}

/* Unsigned immediate, unscaled, pre/post index: shared mnemonic from size/opc. */
inline const char* ls_mnemonic(unsigned size, unsigned opc, bool* wide) {
  *wide = false;
  switch (size) {
    case 0:
      if (opc == 0) {
        return "strb";
      }
      if (opc == 1) {
        return "ldrb";
      }
      if (opc == 2) {
        *wide = true;
        return "ldrsb";
      }
      return "ldrsb";
    case 1:
      if (opc == 0) {
        return "strh";
      }
      if (opc == 1) {
        return "ldrh";
      }
      if (opc == 2) {
        *wide = true;
        return "ldrsh";
      }
      return "ldrsh";
    case 2:
      if (opc == 0) {
        return "str";
      }
      if (opc == 1) {
        return "ldr";
      }
      if (opc == 2) {
        *wide = true;
        return "ldrsw";
      }
      return nullptr;
    case 3:
      if (opc == 0) {
        *wide = true;
        return "str";
      }
      if (opc == 1) {
        *wide = true;
        return "ldr";
      }
      return nullptr;
    default:
      return nullptr;
  }
}

inline bool ls_finish_pair_or_single(DecodedLoadStore* d, LsBuf* b) {
  if (b->n == 0) {
    return false;
  }
  d->ok = true;
  return true;
}

inline bool decode_unsigned(uint32_t insn, DecodedLoadStore* d) {
  /* bits[29:24] = 111001, V = 0 folded into that. */
  if ((insn & 0x3f000000u) != 0x39000000u) {
    return false;
  }
  unsigned size = insn >> 30;
  unsigned opc = (insn >> 22) & 3u;
  unsigned imm12 = (insn >> 10) & 0xfffu;
  unsigned rn = (insn >> 5) & 31u;
  unsigned rt = insn & 31u;
  bool wide = false;
  const char* op = ls_mnemonic(size, opc, &wide);
  if (op == nullptr) {
    return false;
  }
  uint64_t off = static_cast<uint64_t>(imm12) << size;
  LsBuf b{d->text, sizeof(d->text), 0};
  d->text[0] = '\0';
  ls_put(&b, op);
  ls_put(&b, " ");
  ls_reg(&b, rt, wide, false);
  ls_put(&b, ", [");
  ls_reg(&b, rn, true, true);
  if (off != 0) {
    ls_put(&b, ", ");
    ls_imm(&b, static_cast<int64_t>(off));
  }
  ls_put(&b, "]");
  if (rn == 31) {
    d->uses_sp = true;
  }
  ls_note_reg(d, rn);
  if (opc == 0) {
    ls_note_reg(d, rt);
  }
  return ls_finish_pair_or_single(d, &b);
}

inline bool decode_unscaled_family(uint32_t insn, DecodedLoadStore* d) {
  /* bits[29:24] = 111000. bits[11:10] select unscaled / post / pre / reg. */
  if ((insn & 0x3f000000u) != 0x38000000u) {
    return false;
  }
  unsigned size = insn >> 30;
  unsigned opc = (insn >> 22) & 3u;
  unsigned kind = (insn >> 10) & 3u; /* bits 11:10 */
  unsigned rn = (insn >> 5) & 31u;
  unsigned rt = insn & 31u;
  bool wide = false;
  const char* op = ls_mnemonic(size, opc, &wide);
  if (op == nullptr) {
    return false;
  }

  LsBuf b{d->text, sizeof(d->text), 0};
  d->text[0] = '\0';

  if (kind == 2 && ((insn >> 21) & 1u) == 1u) {
    /* Register offset. */
    unsigned rm = (insn >> 16) & 31u;
    unsigned option = (insn >> 13) & 7u;
    unsigned s = (insn >> 12) & 1u;
    if (option != 2 && option != 3 && option != 6 && option != 7) {
      return false;
    }
    ls_put(&b, op);
    ls_put(&b, " ");
    ls_reg(&b, rt, wide, false);
    ls_put(&b, ", [");
    ls_reg(&b, rn, true, true);
    ls_put(&b, ", ");
    bool rm_wide = option == 3 || option == 7;
    ls_reg(&b, rm, rm_wide, false);
    if (!(option == 3 && s == 0)) {
      const char* ext = "uxtw";
      if (option == 3) {
        ext = "lsl";
      } else if (option == 6) {
        ext = "sxtw";
      } else if (option == 7) {
        ext = "sxtx";
      }
      ls_put(&b, ", ");
      ls_put(&b, ext);
      if (s != 0) {
        ls_put(&b, " ");
        ls_imm(&b, static_cast<int64_t>(size));
      }
    }
    ls_put(&b, "]");
    if (rn == 31) {
      d->uses_sp = true;
    }
    ls_note_reg(d, rn);
    ls_note_reg(d, rm);
    if (opc == 0) {
      ls_note_reg(d, rt);
    }
    return ls_finish_pair_or_single(d, &b);
  }

  if (kind == 2) {
    return false;
  }

  int64_t imm = ls_sext((insn >> 12) & 0x1ffu, 9);
  /* Unscaled mnemonics are ldur/stur plus the ldr/str size suffix.
   * Pre/post-index keep ldr/str. */
  bool unscaled = kind == 0;
  if (unscaled) {
    ls_put(&b, op[0] == 'l' ? "ldur" : "stur");
    ls_put(&b, op + 3);
  } else {
    ls_put(&b, op);
  }
  ls_put(&b, " ");
  ls_reg(&b, rt, wide, false);
  ls_put(&b, ", [");
  ls_reg(&b, rn, true, true);
  if (kind == 1) {
    /* post-index: ldr x0, [x1], #imm */
    ls_put(&b, "], ");
    ls_imm(&b, imm);
  } else if (kind == 3) {
    ls_put(&b, ", ");
    ls_imm(&b, imm);
    ls_put(&b, "]!");
  } else {
    if (imm != 0) {
      ls_put(&b, ", ");
      ls_imm(&b, imm);
    }
    ls_put(&b, "]");
  }
  if (rn == 31) {
    d->uses_sp = true;
  }
  ls_note_reg(d, rn);
  if (opc == 0) {
    ls_note_reg(d, rt);
  }
  return ls_finish_pair_or_single(d, &b);
}

inline bool decode_pair(uint32_t insn, DecodedLoadStore* d) {
  /* bits[29:26] = 1010 (integer, V=0). bits[25:23] = mode. */
  if ((insn & 0x3c000000u) != 0x28000000u) {
    return false;
  }
  unsigned mode = (insn >> 23) & 7u;
  if (mode != 1 && mode != 2 && mode != 3) {
    return false;
  }
  unsigned opc = insn >> 30;
  bool wide = (opc & 2u) != 0;
  bool load = (opc & 1u) != 0;
  unsigned rt = insn & 31u;
  unsigned rn = (insn >> 5) & 31u;
  unsigned rt2 = (insn >> 10) & 31u;
  int64_t imm7 = ls_sext((insn >> 15) & 0x7fu, 7);
  unsigned scale = wide ? 3u : 2u;
  int64_t off = imm7 << scale;

  LsBuf b{d->text, sizeof(d->text), 0};
  d->text[0] = '\0';
  ls_put(&b, load ? "ldp" : "stp");
  ls_put(&b, " ");
  ls_reg(&b, rt, wide, false);
  ls_put(&b, ", ");
  ls_reg(&b, rt2, wide, false);
  ls_put(&b, ", [");
  ls_reg(&b, rn, true, true);
  if (mode == 1) {
    ls_put(&b, "], ");
    ls_imm(&b, off);
  } else if (mode == 3) {
    if (off != 0) {
      ls_put(&b, ", ");
      ls_imm(&b, off);
    }
    ls_put(&b, "]!");
  } else {
    if (off != 0) {
      ls_put(&b, ", ");
      ls_imm(&b, off);
    }
    ls_put(&b, "]");
  }
  if (rn == 31) {
    d->uses_sp = true;
  }
  ls_note_reg(d, rn);
  if (!load) {
    ls_note_reg(d, rt);
    ls_note_reg(d, rt2);
  }
  return ls_finish_pair_or_single(d, &b);
}

inline DecodedLoadStore decode_load_store(uint32_t insn) {
  DecodedLoadStore d{};
  d.ok = false;
  d.uses_sp = false;
  d.nregs = 0;
  d.text[0] = '\0';
  if (decode_unsigned(insn, &d)) {
    return d;
  }
  d = {};
  d.text[0] = '\0';
  if (decode_unscaled_family(insn, &d)) {
    return d;
  }
  d = {};
  d.text[0] = '\0';
  if (decode_pair(insn, &d)) {
    return d;
  }
  d = {};
  d.ok = false;
  d.text[0] = '\0';
  return d;
}
