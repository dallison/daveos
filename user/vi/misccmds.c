/*
 * STEVIE - miscellaneous editing commands.
 */

#include "stevie.h"

extern bool_t did_ai;

bool_t OpenForward(int can_ai) {
  LINE *l;
  LPtr *next;
  char *s;
  int newindex = 0;

  if (State == INSERT) {
    s = &Curschar->linep->s[Curschar->index];
  } else {
    s = "";
  }

  if ((next = nextline(Curschar)) == NULL) {
    next = Fileend;
  }

  l = newline((int)strlen(Curschar->linep->s) + SLOP);
  if (l == NULL) {
    emsg("out of memory");
    beep();
    sleep(2);
    return FALSE;
  }
  if (can_ai && P(P_AI)) {
    char *p;

    strcpy(l->s, Curschar->linep->s);
    for (p = l->s; *p == ' ' || *p == TAB; p++) {
    }
    *p = NUL;
    newindex = (int)(p - l->s);
    AppendToInsbuff(l->s);
    if (*s != NUL) {
      strcat(l->s, s);
    }

    if (did_ai) {
      Curschar->linep->s[0] = NUL;
    }
    did_ai = TRUE;
  } else if (*s != NUL) {
    strcpy(l->s, s);
  }
  if (State == INSERT) {
    *s = NUL;
  }

  Curschar->linep->next = l;
  next->linep->prev = l;

  l->prev = Curschar->linep;
  l->next = next->linep;

  if (next == Fileend) {
    l->num = Curschar->linep->num + LINEINC;
  } else if ((l->prev->num + 1) == l->next->num) {
    renum();
  } else {
    l->num = (l->prev->num + l->next->num) / 2;
  }

  *Curschar = *nextline(Curschar);
  Curschar->index = newindex;

  S_NOT_VALID;
  CHANGED;

  return TRUE;
}

bool_t OpenBackward(int can_ai) {
  LINE *l;
  LINE *prev;
  int newindex = 0;

  prev = Curschar->linep->prev;

  l = newline((int)strlen(Curschar->linep->s) + SLOP);
  if (l == NULL) {
    emsg("out of memory");
    beep();
    sleep(2);
    return FALSE;
  }
  Curschar->linep->prev = l;
  prev->next = l;

  l->next = Curschar->linep;
  l->prev = prev;

  if (can_ai && P(P_AI)) {
    char *p;

    strcpy(l->s, Curschar->linep->s);
    for (p = l->s; *p == ' ' || *p == TAB; p++) {
    }
    *p = NUL;
    newindex = (int)(p - l->s);
    AppendToInsbuff(l->s);
    did_ai = TRUE;
  }
  Curschar->linep = Curschar->linep->prev;
  Curschar->index = newindex;

  if (prev == Filetop->linep) {
    Filemem->linep = l;
    renum();
  } else if ((l->prev->num + 1) == l->next->num) {
    renum();
  } else {
    l->num = (l->prev->num + l->next->num) / 2;
  }

  S_NOT_VALID;
  CHANGED;

  return TRUE;
}

int cntllines(LPtr *pbegin, LPtr *pend) {
  LINE *lp;
  int lnum = 1;

  for (lp = pbegin->linep; lp != pend->linep; lp = lp->next) {
    lnum++;
  }
  return lnum;
}

int plines(const char *s) {
  int col = 0;

  if (*s == NUL) {
    return 1;
  }

  for (; *s != NUL; s++) {
    if (*s == TAB && !P(P_LS)) {
      col += P(P_TS) - (col % P(P_TS));
    } else {
      col += chars[(unsigned char)*s].ch_size;
    }
  }

  if (P(P_LS)) {
    col += 1;
  }
  if (P(P_NU)) {
    col += 8;
  }

  return (col + (Columns - 1)) / Columns;
}

void fileinfo(void) {
  long l1 = cntllines(Filemem, Curschar);
  long l2 = cntllines(Filemem, Fileend) - 1;
  long pct = (l2 > 0) ? ((l1 * 100) / l2) : 0;
  char buf[MAX_COLUMNS + 1];

  snprintf(buf, sizeof(buf), "\"%s\"%s line %ld of %ld -- %ld %% --",
           (Filename != NULL) ? Filename : "No File",
           Changed ? " [Modified]" : "", l1, l2, pct);
  msg(buf);
}

LPtr *gotoline(int n) {
  static LPtr l;

  l.index = 0;

  if (n == 0) {
    l = *prevline(Fileend);
  } else {
    LPtr *p;

    for (l = *Filemem; --n > 0; l = *p) {
      if ((p = nextline(&l)) == NULL) {
        break;
      }
    }
  }
  return &l;
}

void inschar(char c) {
  char *p;
  char *pend;

  if (last_command == 'R' && (gchar(Curschar) != NUL)) {
    pchar(Curschar, c);
  } else {
    if (!canincrease(1)) {
      return;
    }

    p = &Curschar->linep->s[strlen(Curschar->linep->s) + 1];
    pend = &Curschar->linep->s[Curschar->index];

    for (; p > pend; p--) {
      *p = *(p - 1);
    }
    *p = c;
  }

  if (RedrawingDisabled) {
    Curschar->index++;
    return;
  }

  if (P(P_SM) && State == INSERT && (c == ')' || c == '}' || c == ']')) {
    LPtr *lpos;
    LPtr csave;

    if ((lpos = showmatch()) == NULL) {
      beep();
    } else if (LINEOF(lpos) >= LINEOF(Topchar)) {
      s_refresh(VALID_TO_CURSCHAR);
      csave = *Curschar;
      *Curschar = *lpos;
      cursupdate(UPDATE_CURSOR);
      windgoto(Cursrow, Curscol);
      delay();
      *Curschar = csave;
      cursupdate(UPDATE_ALL);
    }
  }
  inc(Curschar);

  CHANGED;
}

void insstr(const char *s) {
  char *p;
  char *pend;
  int n = (int)strlen(s);

  if (!canincrease(n)) {
    return;
  }

  p = &Curschar->linep->s[strlen(Curschar->linep->s) + n];
  pend = &Curschar->linep->s[Curschar->index];

  for (; p > pend; p--) {
    *p = *(p - n);
  }

  for (; n > 0; n--) {
    *p++ = *s++;
    Curschar->index++;
  }
  CHANGED;
}

bool_t delchar(bool_t fixpos, bool_t undo) {
  int i;

  if (bufempty() || lineempty(Curschar)) {
    return FALSE;
  }

  if (undo) {
    AppendToUndobuff(mkstr(gchar(Curschar)));
  }

  for (i = Curschar->index + 1; i < Curschar->linep->size; i++) {
    Curschar->linep->s[i - 1] = Curschar->linep->s[i];
  }

  if (fixpos) {
    if (gchar(Curschar) == NUL && Curschar->index > 0 && State != INSERT) {
      Curschar->index--;
    }
  }
  CHANGED;
  return TRUE;
}

/*
 * Join the current line onto the previous one (vim insert-mode BS at column 0).
 * Cursor and Insstart land at the join point.
 */
bool_t join_to_prevline(void) {
  LINE *cur;
  LINE *prev;
  LINE *next;
  int join_col;
  int add;

  cur = Curschar->linep;
  prev = cur->prev;
  if (prev == Filetop->linep) {
    return FALSE;
  }

  join_col = (int)strlen(prev->s);
  add = (int)strlen(cur->s);

  Curschar->linep = prev;
  Curschar->index = join_col;
  if (!canincrease(add)) {
    Curschar->linep = cur;
    Curschar->index = 0;
    return FALSE;
  }

  strcat(prev->s, cur->s);

  next = cur->next;
  prev->next = next;
  next->prev = prev;

  if (Topchar->linep == cur) {
    Topchar->linep = prev;
  }
  if (Filemem->linep == cur) {
    Filemem->linep = prev;
  }
  if (Insstart->linep == cur) {
    Insstart->linep = prev;
    Insstart->index = join_col;
  }

  clrmark(cur);
  free(cur->s);
  free(cur);

  Curschar->linep = prev;
  Curschar->index = join_col;
  S_NOT_VALID;
  CHANGED;
  return TRUE;
}

/* Join the next line onto the current one; cursor stays at the join point. */
bool_t join_to_nextline(void) {
  LINE *cur;
  LINE *nxt;
  LINE *after;
  int join_col;
  int add;

  cur = Curschar->linep;
  nxt = cur->next;
  if (nxt == Fileend->linep) {
    return FALSE;
  }

  join_col = (int)strlen(cur->s);
  add = (int)strlen(nxt->s);
  Curschar->index = join_col;
  if (!canincrease(add)) {
    return FALSE;
  }

  strcat(cur->s, nxt->s);

  after = nxt->next;
  cur->next = after;
  after->prev = cur;

  if (Topchar->linep == nxt) {
    Topchar->linep = cur;
  }
  if (Insstart->linep == nxt) {
    Insstart->linep = cur;
    Insstart->index = join_col;
  }

  clrmark(nxt);
  free(nxt->s);
  free(nxt);

  Curschar->linep = cur;
  Curschar->index = join_col;
  S_NOT_VALID;
  CHANGED;
  return TRUE;
}

void delline(int nlines) {
  LINE *p;
  LINE *q;

  while (nlines-- > 0) {
    if (bufempty()) {
      break;
    }

    if (buf1line()) {
      Curschar->linep->s[0] = NUL;
      Curschar->index = 0;
      CHANGED;
      S_NOT_VALID;
      break;
    }
    p = Curschar->linep->prev;
    q = Curschar->linep->next;

    if (p == Filetop->linep) {
      Filemem->linep = q;
      Topchar->linep = q;
    }
    p->next = q;
    q->prev = p;

    clrmark(Curschar->linep);

    if (Topchar->linep == Curschar->linep) {
      Topchar->linep = q;
    }

    free(Curschar->linep->s);
    free(Curschar->linep);

    Curschar->linep = q;
    Curschar->index = 0;

    S_NOT_VALID;
    CHANGED;

    if (Curschar->linep == Fileend->linep) {
      Curschar->linep = Curschar->linep->prev;
      break;
    }
  }
}
