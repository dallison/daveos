/*
 * STEVIE - search, substitute, global, showmatch, and word motion routines.
 */

#include "stevie.h"
#include "regexp.h"

#define BEGWORD "([^a-zA-Z0-9_]|^)"
#define ENDWORD "([^a-zA-Z0-9_]|$)"

bool_t begword;

static char *mapstring(const char *s) {
  static char ns[MAX_COLUMNS * 2 + 32];
  char *p;

  begword = FALSE;

  for (p = ns; *s; s++) {
    if ((*s == '(') || (*s == ')')) {
      *p++ = '\\';
      *p++ = *s;
      continue;
    }
    if (*s != '\\') {
      *p++ = *s;
      continue;
    }
    if (s[1] == NUL) {
      *p++ = '\\';
      break;
    }
    switch (*++s) {
      case '/':
        *p++ = '/';
        break;

      case '<':
        strcpy(p, BEGWORD);
        p += strlen(BEGWORD);
        begword = TRUE;
        break;

      case '>':
        strcpy(p, ENDWORD);
        p += strlen(ENDWORD);
        break;

      default:
        *p++ = '\\';
        *p++ = *s;
        break;
    }
  }
  *p = NUL;

  return ns;
}

static LPtr *bcksearch(char *str) {
  static LPtr infile;
  LPtr temp;
  LPtr *p;
  regexp *prog;
  char *s;
  int i;
  bool_t want_start = (*str == '^');
  char *match;

  if (str == NULL || *str == NUL) {
    return NULL;
  }

  prog = regcomp(str);
  if (prog == NULL) {
    emsg("Invalid search string");
    return NULL;
  }

  temp = *Curschar;
  p = &temp;
  dec(p);

  if (begword) {
    dec(p);
  }

  i = want_start ? 0 : p->index;

  do {
    s = p->linep->s;

    if (regexec(prog, s, TRUE)) {
      if (want_start) {
        infile.linep = p->linep;
        infile.index = (int)(prog->startp[0] - s);
        free(prog);
        return &infile;
      }

      match = prog->startp[0];

      while (regexec(prog, prog->endp[0], FALSE)) {
        if ((i >= 0) && ((prog->startp[0] - s) > i)) {
          break;
        }
        match = prog->startp[0];
      }

      if ((i >= 0) && ((match - s) > i)) {
        i = -1;
        continue;
      }
      infile.linep = p->linep;
      infile.index = (int)(match - s);
      free(prog);
      return &infile;
    }
    i = -1;
  } while ((p = prevline(p)) != NULL);

  if (!P(P_WS)) {
    free(prog);
    return NULL;
  }

  p = prevline(Fileend);
  do {
    s = p->linep->s;

    if (regexec(prog, s, TRUE)) {
      if (want_start) {
        infile.linep = p->linep;
        infile.index = (int)(prog->startp[0] - s);
        free(prog);
        return &infile;
      }

      match = prog->startp[0];
      while (regexec(prog, prog->endp[0], FALSE)) {
        match = prog->startp[0];
      }

      infile.linep = p->linep;
      infile.index = (int)(match - s);
      free(prog);
      return &infile;
    }
    if (p->linep == Curschar->linep) {
      break;
    }
  } while ((p = prevline(p)) != NULL);

  free(prog);
  return NULL;
}

static LPtr *fwdsearch(char *str) {
  static LPtr infile;
  LPtr *p;
  regexp *prog;
  bool_t want_start = (*str == '^');
  char *s;
  int i;

  prog = regcomp(str);
  if (prog == NULL) {
    emsg("Invalid search string");
    return NULL;
  }
  p = Curschar;
  i = Curschar->index + 1;
  if (i > (int)strlen(p->linep->s)) {
    i = (int)strlen(p->linep->s);
  }
  do {
    bool_t at_bol = (i == 0);
    s = p->linep->s + i;
    i = 0;

    if (regexec(prog, s, at_bol)) {
      if (want_start && (s != p->linep->s)) {
        continue;
      }

      infile.linep = p->linep;
      infile.index = (int)(prog->startp[0] - p->linep->s);
      free(prog);
      return &infile;
    }
  } while ((p = nextline(p)) != NULL);

  if (!P(P_WS)) {
    free(prog);
    return NULL;
  }

  for (p = Filemem; p != NULL; p = nextline(p)) {
    s = p->linep->s;

    if (regexec(prog, s, TRUE)) {
      infile.linep = p->linep;
      infile.index = (int)(prog->startp[0] - s);
      free(prog);
      return &infile;
    }
    if (p->linep == Curschar->linep) {
      break;
    }
  }

  free(prog);
  return NULL;
}

static char *laststr = NULL;
static int lastsdir;

static LPtr *ssearch(int dir, char *str) {
  LPtr *pos;

  reg_ic = P(P_IC);

  if (laststr != str) {
    if (laststr != NULL) {
      free(laststr);
    }
    laststr = strsave(str);
  }
  lastsdir = dir;

  if (dir == BACKWARD) {
    pos = bcksearch(mapstring(str));
  } else {
    pos = fwdsearch(mapstring(str));
  }

  if (pos != NULL && begword) {
    if (pos->index != 0) {
      pos->index += 1;
    }
  }
  return pos;
}

bool_t dosearch(int dir, char *str) {
  LPtr *p;

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  if ((p = ssearch(dir, str)) == NULL) {
    msg("Pattern not found");
    return FALSE;
  } else {
    setpcmark();
    *Curschar = *p;
    return TRUE;
  }
}

void searchagain(int dir) {
  if (laststr == NULL) {
    beep();
  } else {
    dosearch(dir, laststr);
  }
  lastsdir = dir;
}

#define OTHERDIR(x) (((x) == FORWARD) ? BACKWARD : FORWARD)

bool_t repsearch(bool_t flag) {
  int dir = lastsdir;
  bool_t found;

  if (laststr == NULL) {
    beep();
    return FALSE;
  }
  found = dosearch(flag ? OTHERDIR(lastsdir) : lastsdir, laststr);
  lastsdir = dir;
  return found;
}

void regerror(char *s) { emsg(s); }

void dosub(LPtr *lp, LPtr *up, char *cmd) {
  LINE *cp;
  char *pat, *sub;
  regexp *prog;
  int nsubs;
  bool_t do_all;
  int n;

  if (lp->linep == NULL) {
    *up = *lp = *Curschar;
  } else if (up->linep == NULL) {
    *up = *lp;
  }

  pat = ++cmd;
  while (*cmd) {
    if (cmd[0] == '/' && cmd[-1] != '\\') {
      *cmd++ = NUL;
      break;
    }
    cmd++;
  }

  if (*pat == NUL) {
    emsg("NULL pattern specified");
    return;
  }
  sub = cmd;

  do_all = FALSE;
  while (*cmd) {
    if (cmd[0] == '/' && cmd[-1] != '\\') {
      do_all = (cmd[1] == 'g');
      *cmd = NUL;
      break;
    }
    cmd++;
  }

  reg_ic = P(P_IC);

  prog = regcomp(pat);
  if (prog == NULL) {
    emsg("Invalid search string");
    return;
  }
  nsubs = 0;

  ResetBuffers();
  n = RowNumber(lp);

  cp = lp->linep;
  for (; cp != Fileend->linep && cp != NULL; cp = cp->next, n++) {
    if (regexec(prog, cp->s, TRUE)) {
      char *ns, *sns, *p;

      Curschar->linep = cp;

      sns = ns = alloc(2048);
      if (ns == NULL) {
        break;
      }
      *sns = NUL;

      p = cp->s;
      do {
        for (ns = sns; *ns; ns++) {
        }
        while (p < prog->startp[0]) {
          *ns++ = *p++;
        }
        regsub(prog, sub, ns);
        p = prog->endp[0];
      } while (*p != NUL && regexec(prog, p, FALSE) && do_all);

      for (ns = sns; *ns; ns++) {
      }
      while (*p) {
        *ns++ = *p++;
      }
      *ns = NUL;

      AppendPositionToUndoUndobuff(0, n);
      AppendPositionToUndobuff(0, n);
      AppendToUndoUndobuff("c$");
      AppendToUndobuff("c$");
      AppendToUndoUndobuff(sns);
      AppendToUndobuff(cp->s);
      AppendToUndoUndobuff(ESC_STR);
      AppendToUndobuff(ESC_STR);

      free(cp->s);
      cp->s = strsave(sns);
      cp->size = (int)strlen(cp->s) + 1;
      free(sns);
      nsubs++;
    }
    if (cp == up->linep) {
      break;
    }
  }

  if (nsubs) {
    CHANGED;
    S_NOT_VALID;
    AppendPositionToUndoUndobuff(0, 1);
    AppendPositionToUndobuff(0, 1);
    beginline(TRUE);
    if (nsubs >= P(P_RP)) {
      smsg("%d substitution%s", nsubs, (nsubs > 1) ? "s" : "");
    }
  } else {
    msg("No match");
  }

  free(prog);
}

void doglob(LPtr *lp, LPtr *up, char *cmd) {
  LINE *cp;
  char *pat;
  regexp *prog;
  int ndone;
  char cmdchar = NUL;
  int nu;
  int nuu = 0;

  if (lp->linep == NULL) {
    *lp = *Filemem;
    *up = *Fileend;
  } else if (up->linep == NULL) {
    *up = *lp;
  }

  pat = ++cmd;
  while (*cmd) {
    if (cmd[0] == '/' && cmd[-1] != '\\') {
      cmdchar = cmd[1];
      *cmd = NUL;
      break;
    }
    cmd++;
  }
  if (cmdchar == NUL) {
    cmdchar = 'p';
  }

  reg_ic = P(P_IC);

  if (cmdchar != 'd' && cmdchar != 'p') {
    emsg("Invalid command character");
    return;
  }
  prog = regcomp(pat);
  if (prog == NULL) {
    emsg("Invalid search string");
    return;
  }
  msg("");
  ndone = 0;

  nu = RowNumber(lp);
  if (cmdchar == 'd') {
    ResetBuffers();
    nuu = nu;
  }
  cp = lp->linep;
  for (; cp != Fileend->linep && cp != NULL; cp = cp->next, nu++) {
    LINE *next_cp = cp->next;
    bool_t is_last = (cp == up->linep);

    if (regexec(prog, cp->s, TRUE)) {
      Curschar->linep = cp;
      Curschar->index = 0;

      switch (cmdchar) {
        case 'd':
          AppendPositionToUndoUndobuff(0, nuu);
          AppendToUndoUndobuff("dd");
          if (buf1line() && (ndone == 0)) {
            AppendToUndobuff("a");
          } else if (buf1line()) {
            AppendToUndobuff("j");
            AppendToUndobuff("I");
          } else if (cp->next == Fileend->linep) {
            AppendPositionToUndobuff(0, nu);
            AppendToUndobuff("o");
          } else {
            AppendPositionToUndobuff(0, nu);
            AppendToUndobuff("O");
          }
          AppendToUndobuff(cp->s);
          AppendToUndobuff(ESC_STR);

          delline(1);
          break;

        case 'p':
          if (P(P_NU)) {
            outstr(mkline(nu));
          }
          s_cursor_off();
          outstr(format_line(cp->s, NULL));
          s_cursor_on();
          outstr("\r\n");
          break;
      }
      ndone++;
    } else if (cmdchar == 'd') {
      nuu++;
    }
    if (is_last) {
      break;
    }
    if (cmdchar == 'd') {
      /* delline freed cp; step via saved next_cp */
      cp = next_cp->prev;
    }
  }

  if (ndone) {
    switch (cmdchar) {
      case 'd':
        S_NOT_VALID;
        AppendPositionToUndobuff(0, 1);
        if (ndone >= P(P_RP)) {
          smsg("%d fewer line%s", ndone, (ndone > 1) ? "s" : "");
        }
        break;

      case 'p':
        wait_return();
        break;
    }
    stuffReadbuff("^");
  } else {
    msg("No match");
  }

  free(prog);
}

static char lastc = NUL;
static int lastcdir;
static int lastctype;

bool_t searchc(char c, int dir, int type) {
  LPtr save = *Curschar;

  lastc = c;
  lastcdir = dir;
  lastctype = type;

  if (type) {
    (dir == FORWARD) ? oneright() : oneleft();
  }

  while ((dir == FORWARD) ? oneright() : oneleft()) {
    if (gchar(Curschar) == c) {
      if (type) {
        (dir == FORWARD) ? oneleft() : oneright();
      }
      return TRUE;
    }
  }
  *Curschar = save;
  return FALSE;
}

bool_t crepsearch(int flag) {
  int dir = lastcdir;
  int rval;

  if (lastc == NUL) {
    return FALSE;
  }

  rval = searchc(lastc, flag ? OTHERDIR(lastcdir) : lastcdir, lastctype);
  lastcdir = dir;
  return rval;
}

LPtr *showmatch(void) {
  static LPtr pos;
  int (*move)(LPtr *);
  char initc = gchar(Curschar);
  char findc;
  char c;
  int count = 0;

  pos = *Curschar;

  switch (initc) {
    case '(':
      findc = ')';
      move = inc;
      break;
    case ')':
      findc = '(';
      move = dec;
      break;
    case '{':
      findc = '}';
      move = inc;
      break;
    case '}':
      findc = '{';
      move = dec;
      break;
    case '[':
      findc = ']';
      move = inc;
      break;
    case ']':
      findc = '[';
      move = dec;
      break;
    default:
      return NULL;
  }

  while ((*move)(&pos) != -1) {
    c = gchar(&pos);
    if (c == initc) {
      count++;
    } else if (c == findc) {
      if (count == 0) {
        return &pos;
      }
      count--;
    }
  }
  return NULL;
}

bool_t findfunc(int dir) {
  LPtr *curr = Curschar;

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  do {
    curr = (dir == FORWARD) ? nextline(curr) : prevline(curr);
    if (curr != NULL && curr->linep->s[0] == '{') {
      setpcmark();
      *Curschar = *curr;
      return TRUE;
    }
  } while (curr != NULL);

  return FALSE;
}

static int stype;

#define C0(c) (((c) == ' ') || ((c) == '\t') || ((c) == NUL))
#define C1(c) \
  (isalpha((unsigned char)(c)) || isdigit((unsigned char)(c)) || ((c) == '_'))

static int cls(char c) {
  if (C0(c)) {
    return 0;
  }
  if (C1(c)) {
    return 1;
  }
  return (stype == 0) ? 2 : 1;
}

LPtr *fwd_word(LPtr *p, int type) {
  static LPtr pos;
  int sclass = cls(gchar(p));

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  pos = *p;
  stype = type;

  if (inc(&pos) == -1) {
    return NULL;
  }

  if (sclass != 0) {
    while (cls(gchar(&pos)) == sclass) {
      if (inc(&pos) == -1) {
        return NULL;
      }
    }
    if (cls(gchar(&pos)) != 0) {
      return &pos;
    }
  }

  while (cls(gchar(&pos)) == 0) {
    if (pos.index == 0 && pos.linep->s[0] == NUL) {
      break;
    }
    if (inc(&pos) == -1) {
      return NULL;
    }
  }

  return &pos;
}

LPtr *bck_word(LPtr *p, int type) {
  static LPtr pos;
  int sclass = cls(gchar(p));

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  pos = *p;
  stype = type;

  if (dec(&pos) == -1) {
    return NULL;
  }

  if (cls(gchar(&pos)) == sclass && sclass != 0) {
    while (cls(gchar(&pos)) == sclass) {
      if (dec(&pos) == -1) {
        return NULL;
      }
    }
    inc(&pos);
    return &pos;
  }

  while (cls(gchar(&pos)) == 0) {
    if (pos.index == 0 && pos.linep->s[0] == NUL) {
      return &pos;
    }
    if (dec(&pos) == -1) {
      return NULL;
    }
  }

  sclass = cls(gchar(&pos));

  while (cls(gchar(&pos)) == sclass) {
    if (dec(&pos) == -1) {
      return NULL;
    }
  }
  inc(&pos);

  return &pos;
}

LPtr *end_word(LPtr *p, int type) {
  static LPtr pos;
  int sclass = cls(gchar(p));

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  pos = *p;
  stype = type;

  if (inc(&pos) == -1) {
    return NULL;
  }
  dec(&pos);

  if (cls(gchar(&pos)) == sclass && sclass != 0) {
    while (cls(gchar(&pos)) == sclass) {
      if (inc(&pos) == -1) {
        return NULL;
      }
    }
    dec(&pos);
    return &pos;
  }

  while (cls(gchar(&pos)) == 0) {
    if (inc(&pos) == -1) {
      return NULL;
    }
  }

  sclass = cls(gchar(&pos));

  while (cls(gchar(&pos)) == sclass) {
    if (inc(&pos) == -1) {
      return NULL;
    }
  }
  dec(&pos);

  return &pos;
}
