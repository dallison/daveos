/*
 * Modified Henry Spencer regcomp and regexec for STEVIE.
 *
 * Copyright (c) 1986 by University of Toronto.
 * Written by Henry Spencer. Not derived from licensed software.
 * Modified for STEVIE (case-insensitive flag and at_bol parameter).
 */

#include "env.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "regexp.h"
#include "regmagic.h"

extern char *alloc(unsigned size);
extern char *strsave(const char *string);

#define END 0
#define BOL 1
#define EOL 2
#define ANY 3
#define ANYOF 4
#define ANYBUT 5
#define BRANCH 6
#define BACK 7
#define EXACTLY 8
#define NOTHING 9
#define STAR 10
#define PLUS 11
#define OPEN 20
#define CLOSE 30

#define OP(p) (*(p))
#define NEXT(p) (((*((p) + 1) & 0377) << 8) + (*((p) + 2) & 0377))
#define OPERAND(p) ((p) + 3)

#define UCHARAT(p) ((int)*(unsigned char *)(p))

#define FAIL(m)   \
  {               \
    regerror(m);  \
    return NULL;  \
  }
#define ISMULT(c) ((c) == '*' || (c) == '+' || (c) == '?')
#define META "^$.[()|?+*\\"

#define HASWIDTH 01
#define SIMPLE 02
#define SPSTART 04
#define WORST 0

int reg_ic = 0;

#define mkup(c) \
  ((islower((unsigned char)(c)) && reg_ic) ? toupper((unsigned char)(c)) : (unsigned char)(c))

static char *regparse;
static int regnpar;
static char regdummy;
static char *regcode;
static long regsize;

static char *reg(int paren, int *flagp);
static char *regbranch(int *flagp);
static char *regpiece(int *flagp);
static char *regatom(int *flagp);
static char *regnode(char op);
static char *regnext(char *p);
static void regc(char b);
static void reginsert(char op, char *opnd);
static void regtail(char *p, char *val);
static void regoptail(char *p, char *val);
static int regtry(regexp *prog, char *string);
static int regmatch(char *prog);
static int regrepeat(char *p);
static int cstrncmp(const char *s1, const char *s2, int n);
static char *cstrchr(char *s, char c);

regexp *regcomp(char *exp) {
  regexp *r;
  char *scan;
  char *longest;
  size_t len;
  int flags;

  if (exp == NULL) {
    FAIL("NULL argument");
  }

  regparse = exp;
  regnpar = 1;
  regsize = 0L;
  regcode = &regdummy;
  regc((char)MAGIC);
  if (reg(0, &flags) == NULL) {
    return NULL;
  }

  if (regsize >= 32767L) {
    FAIL("regexp too big");
  }

  r = (regexp *)alloc((unsigned)(sizeof(regexp) + (size_t)regsize));
  if (r == NULL) {
    FAIL("out of space");
  }

  regparse = exp;
  regnpar = 1;
  regcode = r->program;
  regc((char)MAGIC);
  if (reg(0, &flags) == NULL) {
    free(r);
    return NULL;
  }

  r->regstart = '\0';
  r->reganch = 0;
  r->regmust = NULL;
  r->regmlen = 0;
  scan = r->program + 1;
  if (OP(regnext(scan)) == END) {
    scan = OPERAND(scan);

    if (OP(scan) == EXACTLY) {
      r->regstart = *OPERAND(scan);
    } else if (OP(scan) == BOL) {
      r->reganch++;
    }

    if (flags & SPSTART) {
      longest = NULL;
      len = 0;
      for (; scan != NULL; scan = regnext(scan)) {
        if (OP(scan) == EXACTLY && strlen(OPERAND(scan)) >= len) {
          longest = OPERAND(scan);
          len = strlen(OPERAND(scan));
        }
      }
      r->regmust = longest;
      r->regmlen = (int)len;
    }
  }
  return r;
}

static char *reg(int paren, int *flagp) {
  char *ret;
  char *br;
  char *ender;
  int parno = 0;
  int flags;

  *flagp = HASWIDTH;

  if (paren) {
    if (regnpar >= NSUBEXP) {
      FAIL("too many ()");
    }
    parno = regnpar;
    regnpar++;
    ret = regnode((char)(OPEN + parno));
  } else {
    ret = NULL;
  }

  br = regbranch(&flags);
  if (br == NULL) {
    return NULL;
  }
  if (ret != NULL) {
    regtail(ret, br);
  } else {
    ret = br;
  }
  if (!(flags & HASWIDTH)) {
    *flagp &= ~HASWIDTH;
  }
  *flagp |= flags & SPSTART;
  while (*regparse == '|') {
    regparse++;
    br = regbranch(&flags);
    if (br == NULL) {
      return NULL;
    }
    regtail(ret, br);
    if (!(flags & HASWIDTH)) {
      *flagp &= ~HASWIDTH;
    }
    *flagp |= flags & SPSTART;
  }

  ender = regnode((char)(paren ? CLOSE + parno : END));
  regtail(ret, ender);

  for (br = ret; br != NULL; br = regnext(br)) {
    regoptail(br, ender);
  }

  if (paren && *regparse++ != ')') {
    FAIL("unmatched ()");
  } else if (!paren && *regparse != '\0') {
    if (*regparse == ')') {
      FAIL("unmatched ()");
    } else {
      FAIL("junk on end");
    }
  }
  return ret;
}

static char *regbranch(int *flagp) {
  char *ret;
  char *chain;
  char *latest;
  int flags;

  *flagp = WORST;

  ret = regnode(BRANCH);
  chain = NULL;
  while (*regparse != '\0' && *regparse != '|' && *regparse != ')') {
    latest = regpiece(&flags);
    if (latest == NULL) {
      return NULL;
    }
    *flagp |= flags & HASWIDTH;
    if (chain == NULL) {
      *flagp |= flags & SPSTART;
    } else {
      regtail(chain, latest);
    }
    chain = latest;
  }
  if (chain == NULL) {
    (void)regnode(NOTHING);
  }

  return ret;
}

static char *regpiece(int *flagp) {
  char *ret;
  char op;
  char *next;
  int flags;

  ret = regatom(&flags);
  if (ret == NULL) {
    return NULL;
  }

  op = *regparse;
  if (!ISMULT(op)) {
    *flagp = flags;
    return ret;
  }
  if (!(flags & HASWIDTH) && op != '?') {
    FAIL("*+ operand could be empty");
  }
  *flagp = (op != '+') ? (WORST | SPSTART) : (WORST | HASWIDTH);

  if (op == '*' && (flags & SIMPLE)) {
    reginsert(STAR, ret);
  } else if (op == '*') {
    reginsert(BRANCH, ret);
    regoptail(ret, regnode(BACK));
    regoptail(ret, ret);
    regtail(ret, regnode(BRANCH));
    regtail(ret, regnode(NOTHING));
  } else if (op == '+' && (flags & SIMPLE)) {
    reginsert(PLUS, ret);
  } else if (op == '+') {
    next = regnode(BRANCH);
    regtail(ret, next);
    regtail(regnode(BACK), ret);
    regtail(next, regnode(BRANCH));
    regtail(ret, regnode(NOTHING));
  } else if (op == '?') {
    reginsert(BRANCH, ret);
    regtail(ret, regnode(BRANCH));
    next = regnode(NOTHING);
    regtail(ret, next);
    regoptail(ret, next);
  }
  regparse++;
  if (ISMULT(*regparse)) {
    FAIL("nested *?+");
  }

  return ret;
}

static char *regatom(int *flagp) {
  char *ret;
  int flags;

  *flagp = WORST;

  switch (*regparse++) {
    case '^':
      ret = regnode(BOL);
      break;
    case '$':
      ret = regnode(EOL);
      break;
    case '.':
      ret = regnode(ANY);
      *flagp |= HASWIDTH | SIMPLE;
      break;
    case '[': {
      int cls_ch;
      int classend;

      if (*regparse == '^') {
        ret = regnode(ANYBUT);
        regparse++;
      } else {
        ret = regnode(ANYOF);
      }
      if (*regparse == ']' || *regparse == '-') {
        regc(*regparse++);
      }
      while (*regparse != '\0' && *regparse != ']') {
        if (*regparse == '-') {
          regparse++;
          if (*regparse == ']' || *regparse == '\0') {
            regc('-');
          } else {
            cls_ch = UCHARAT(regparse - 2) + 1;
            classend = UCHARAT(regparse);
            if (cls_ch > classend + 1) {
              FAIL("invalid [] range");
            }
            for (; cls_ch <= classend; cls_ch++) {
              regc((char)cls_ch);
            }
            regparse++;
          }
        } else {
          regc(*regparse++);
        }
      }
      regc('\0');
      if (*regparse != ']') {
        FAIL("unmatched []");
      }
      regparse++;
      *flagp |= HASWIDTH | SIMPLE;
    } break;
    case '(':
      ret = reg(1, &flags);
      if (ret == NULL) {
        return NULL;
      }
      *flagp |= flags & (HASWIDTH | SPSTART);
      break;
    case '\0':
    case '|':
    case ')':
      FAIL("internal urp");
    case '?':
    case '+':
    case '*':
      FAIL("?+* follows nothing");
    case '\\':
      if (*regparse == '\0') {
        FAIL("trailing \\");
      }
      ret = regnode(EXACTLY);
      regc(*regparse++);
      regc('\0');
      *flagp |= HASWIDTH | SIMPLE;
      break;
    default: {
      int len;
      char ender;

      regparse--;
      len = (int)strcspn(regparse, META);
      if (len <= 0) {
        FAIL("internal disaster");
      }
      ender = *(regparse + len);
      if (len > 1 && ISMULT(ender)) {
        len--;
      }
      *flagp |= HASWIDTH;
      if (len == 1) {
        *flagp |= SIMPLE;
      }
      ret = regnode(EXACTLY);
      while (len > 0) {
        regc(*regparse++);
        len--;
      }
      regc('\0');
    } break;
  }

  return ret;
}

static char *regnode(char op) {
  char *ret = regcode;
  char *ptr;

  if (ret == &regdummy) {
    regsize += 3;
    return ret;
  }
  ptr = ret;
  *ptr++ = op;
  *ptr++ = '\0';
  *ptr++ = '\0';
  regcode = ptr;

  return ret;
}

static void regc(char b) {
  if (regcode != &regdummy) {
    *regcode++ = b;
  } else {
    regsize++;
  }
}

static void reginsert(char op, char *opnd) {
  char *src;
  char *dst;
  char *place;

  if (regcode == &regdummy) {
    regsize += 3;
    return;
  }
  src = regcode;
  regcode += 3;
  dst = regcode;
  while (src > opnd) {
    *--dst = *--src;
  }

  place = opnd;
  *place++ = op;
  *place++ = '\0';
  *place = '\0';
}

static void regtail(char *p, char *val) {
  char *scan;
  char *temp;
  int offset;

  if (p == &regdummy) {
    return;
  }

  scan = p;
  for (;;) {
    temp = regnext(scan);
    if (temp == NULL) {
      break;
    }
    scan = temp;
  }

  if (OP(scan) == BACK) {
    offset = (int)(scan - val);
  } else {
    offset = (int)(val - scan);
  }
  *(scan + 1) = (char)((offset >> 8) & 0377);
  *(scan + 2) = (char)(offset & 0377);
}

static void regoptail(char *p, char *val) {
  if (p == NULL || p == &regdummy || OP(p) != BRANCH) {
    return;
  }
  regtail(OPERAND(p), val);
}

static char *reginput;
static char *regbol;
static char **regstartp;
static char **regendp;

int regexec(regexp *prog, char *string, int at_bol) {
  char *s;

  if (prog == NULL || string == NULL) {
    regerror("NULL parameter");
    return 0;
  }
  if (UCHARAT(prog->program) != MAGIC) {
    regerror("corrupted program");
    return 0;
  }
  if (prog->regmust != NULL) {
    s = string;
    while ((s = cstrchr(s, prog->regmust[0])) != NULL) {
      if (cstrncmp(s, prog->regmust, prog->regmlen) == 0) {
        break;
      }
      s++;
    }
    if (s == NULL) {
      return 0;
    }
  }
  regbol = at_bol ? string : NULL;

  if (prog->reganch) {
    return regtry(prog, string);
  }

  s = string;
  if (prog->regstart != '\0') {
    while ((s = cstrchr(s, prog->regstart)) != NULL) {
      if (regtry(prog, s)) {
        return 1;
      }
      s++;
    }
  } else {
    do {
      if (regtry(prog, s)) {
        return 1;
      }
    } while (*s++ != '\0');
  }

  return 0;
}

static int regtry(regexp *prog, char *string) {
  int i;
  char **sp;
  char **ep;

  reginput = string;
  regstartp = prog->startp;
  regendp = prog->endp;

  sp = prog->startp;
  ep = prog->endp;
  for (i = NSUBEXP; i > 0; i--) {
    *sp++ = NULL;
    *ep++ = NULL;
  }
  if (regmatch(prog->program + 1)) {
    prog->startp[0] = string;
    prog->endp[0] = reginput;
    return 1;
  }
  return 0;
}

static int regmatch(char *prog) {
  char *scan = prog;
  char *next;

  while (scan != NULL) {
    next = regnext(scan);

    switch (OP(scan)) {
      case BOL:
        if (reginput != regbol) {
          return 0;
        }
        break;
      case EOL:
        if (*reginput != '\0') {
          return 0;
        }
        break;
      case ANY:
        if (*reginput == '\0') {
          return 0;
        }
        reginput++;
        break;
      case EXACTLY: {
        int len;
        char *opnd = OPERAND(scan);

        if (mkup(*opnd) != mkup(*reginput)) {
          return 0;
        }
        len = (int)strlen(opnd);
        if (len > 1 && cstrncmp(opnd, reginput, len) != 0) {
          return 0;
        }
        reginput += len;
      } break;
      case ANYOF:
        if (*reginput == '\0' || strchr(OPERAND(scan), *reginput) == NULL) {
          return 0;
        }
        reginput++;
        break;
      case ANYBUT:
        if (*reginput == '\0' || strchr(OPERAND(scan), *reginput) != NULL) {
          return 0;
        }
        reginput++;
        break;
      case NOTHING:
      case BACK:
        break;
      case OPEN + 1:
      case OPEN + 2:
      case OPEN + 3:
      case OPEN + 4:
      case OPEN + 5:
      case OPEN + 6:
      case OPEN + 7:
      case OPEN + 8:
      case OPEN + 9: {
        int no = OP(scan) - OPEN;
        char *save = reginput;

        if (regmatch(next)) {
          if (regstartp[no] == NULL) {
            regstartp[no] = save;
          }
          return 1;
        }
        return 0;
      }
      case CLOSE + 1:
      case CLOSE + 2:
      case CLOSE + 3:
      case CLOSE + 4:
      case CLOSE + 5:
      case CLOSE + 6:
      case CLOSE + 7:
      case CLOSE + 8:
      case CLOSE + 9: {
        int no = OP(scan) - CLOSE;
        char *save = reginput;

        if (regmatch(next)) {
          if (regendp[no] == NULL) {
            regendp[no] = save;
          }
          return 1;
        }
        return 0;
      }
      case BRANCH: {
        char *save;

        if (OP(next) != BRANCH) {
          next = OPERAND(scan);
        } else {
          do {
            save = reginput;
            if (regmatch(OPERAND(scan))) {
              return 1;
            }
            reginput = save;
            scan = regnext(scan);
          } while (scan != NULL && OP(scan) == BRANCH);
          return 0;
        }
      } break;
      case STAR:
      case PLUS: {
        char nextch = '\0';
        int no;
        char *save;
        int min;

        if (OP(next) == EXACTLY) {
          nextch = *OPERAND(next);
        }
        min = (OP(scan) == STAR) ? 0 : 1;
        save = reginput;
        no = regrepeat(OPERAND(scan));
        while (no >= min) {
          if (nextch == '\0' || mkup(*reginput) == mkup(nextch)) {
            if (regmatch(next)) {
              return 1;
            }
          }
          no--;
          reginput = save + no;
        }
        return 0;
      }
      case END:
        return 1;
      default:
        regerror("memory corruption");
        return 0;
    }

    scan = next;
  }

  regerror("corrupted pointers");
  return 0;
}

static int regrepeat(char *p) {
  int count = 0;
  char *scan = reginput;
  char *opnd = OPERAND(p);

  switch (OP(p)) {
    case ANY:
      count = (int)strlen(scan);
      scan += count;
      break;
    case EXACTLY:
      while (*scan != '\0' && mkup(*opnd) == mkup(*scan)) {
        count++;
        scan++;
      }
      break;
    case ANYOF:
      while (*scan != '\0' && strchr(opnd, *scan) != NULL) {
        count++;
        scan++;
      }
      break;
    case ANYBUT:
      while (*scan != '\0' && strchr(opnd, *scan) == NULL) {
        count++;
        scan++;
      }
      break;
    default:
      regerror("internal foulup");
      count = 0;
      break;
  }
  reginput = scan;

  return count;
}

static char *regnext(char *p) {
  int offset;

  if (p == &regdummy) {
    return NULL;
  }

  offset = NEXT(p);
  if (offset == 0) {
    return NULL;
  }

  if (OP(p) == BACK) {
    return p - offset;
  }
  return p + offset;
}

static int cstrncmp(const char *s1, const char *s2, int n) {
  if (!reg_ic) {
    return strncmp(s1, s2, (size_t)n);
  }
  for (int i = 0; i < n; i++) {
    int c1 = mkup(s1[i]);
    int c2 = mkup(s2[i]);
    if (c1 != c2) {
      return c1 - c2;
    }
    if (s1[i] == '\0') {
      return 0;
    }
  }
  return 0;
}

static char *cstrchr(char *s, char c) {
  char *p;

  for (p = s; *p; p++) {
    if (mkup(*p) == mkup(c)) {
      return p;
    }
  }
  return NULL;
}
