/*
 * STEVIE - file read/write routines.
 */

#include "stevie.h"

void filemess(const char *s) {
  snprintf(IObuff, IOSIZE, "\"%s\" %s", ((Filename == NULL) ? "" : Filename), s);
  msg(IObuff);
}

void renum(void) {
  LPtr *p;
  unsigned long l = 0;

  for (p = Filemem; p != NULL; p = nextline(p), l += LINEINC) {
    p->linep->num = l;
  }

  Fileend->linep->num = 0xffffffffUL;
}

bool_t readfile(const char *fname, LPtr *fromp, bool_t nochangename) {
  FILE *f;
  LINE *curr;
  char buf2[80];
  int c;
  int IObuffsize = 0;
  long nchars = 0;
  int linecnt = 0;
  bool_t wasempty = bufempty();
  int nonascii = 0;
  int nulls = 0;
  bool_t incomplete = FALSE;
  bool_t toolong = FALSE;

  curr = fromp->linep;

  if (!nochangename) {
    Filename = strsave(fname);
  }

  f = fopen(fname, "r");
  if (f == NULL) {
    s_refresh(NOT_VALID);
    filemess("");
    return TRUE;
  }
  S_NOT_VALID;

  do {
    c = getc(f);

    if (c == EOF) {
      if (IObuffsize == 0) {
        break;
      }
      incomplete = TRUE;
      c = NL;
    }
    if (c >= 0x80) {
      c -= 0x80;
      nonascii++;
    }
    if (c == NL || IObuffsize == (IOSIZE - 1)) {
      LINE *lp;

      if (c != NL) {
        toolong = TRUE;
      }

      IObuff[IObuffsize++] = NUL;
      lp = newline(IObuffsize);
      if (lp == NULL) {
        fprintf(stderr, "not enough memory - should never happen\n");
        fclose(f);
        getout(1);
      }
      strcpy(lp->s, IObuff);

      curr->next->prev = lp;
      lp->next = curr->next;

      curr->next = lp;
      lp->prev = curr;

      curr = lp;
      IObuffsize = 0;
      linecnt++;
    } else if (c == NUL) {
      nulls++;
    } else {
      IObuff[IObuffsize++] = (char)c;
    }

    nchars++;
  } while (!incomplete && !toolong);

  fclose(f);

  if (wasempty && linecnt != 0) {
    LINE *dummy = Filemem->linep;

    Filemem->linep = Filemem->linep->next;
    Filemem->linep->prev = Filetop->linep;
    Filetop->linep->next = Filemem->linep;

    Curschar->linep = Filemem->linep;
    Topchar->linep = Filemem->linep;

    free(dummy->s);
    free(dummy);
  }
  renum();

  if (toolong) {
    s_refresh(NOT_VALID);
    snprintf(IObuff, IOSIZE, "\"%s\" Line too long", fname);
    msg(IObuff);
    return FALSE;
  }
  s_refresh(NOT_VALID);

  snprintf(IObuff, IOSIZE, "\"%s\" %s%d line%s, %ld character%s", fname,
           incomplete ? "[Incomplete last line] " : "", linecnt,
           (linecnt != 1) ? "s" : "", nchars, (nchars != 1) ? "s" : "");

  buf2[0] = NUL;
  if (nonascii || nulls) {
    if (nonascii) {
      if (nulls) {
        snprintf(buf2, sizeof(buf2), " (%d null, %d non-ASCII)", nulls,
                 nonascii);
      } else {
        snprintf(buf2, sizeof(buf2), " (%d non-ASCII)", nonascii);
      }
    } else {
      snprintf(buf2, sizeof(buf2), " (%d null)", nulls);
    }
  }
  strcat(IObuff, buf2);
  msg(IObuff);

  return FALSE;
}

static void make_backup_name(const char *fname, char *out, size_t cap) {
  const char *slash = strrchr(fname, '/');
  size_t dirlen = slash ? (size_t)(slash - fname + 1) : 0;
  const char *base = slash ? slash + 1 : fname;
  size_t baselen = strlen(base);
  const char *suffix = ".bak";

  /* Keep basename <= 27 chars (davefs NAME_MAX - 1). */
  if (baselen > 4 && strcmp(base + baselen - 4, ".bak") == 0) {
    suffix = ".bk~";
  }
  if (baselen > 23) {
    baselen = 23;
  }
  if (dirlen + baselen + 5 > cap) {
    snprintf(out, cap, "%s~", fname);
    return;
  }
  if (dirlen > 0) {
    memcpy(out, fname, dirlen);
  }
  memcpy(out + dirlen, base, baselen);
  memcpy(out + dirlen + baselen, suffix, 5);
}

bool_t writeit(const char *fname, LPtr *start, LPtr *end) {
  FILE *f;
  char bakname[512];
  bool_t had_backup = FALSE;
  long nchars;
  int lines;
  LPtr *p;

  snprintf(IObuff, IOSIZE, "\"%s\"", fname);
  msg(IObuff);

  make_backup_name(fname, bakname, sizeof(bakname));
  (void)remove(bakname);
  if (rename(fname, bakname) == 0) {
    had_backup = TRUE;
  }

  f = P(P_CR) ? fopen(fname, "w") : fopenb(fname, "w");
  if (f == NULL) {
    if (had_backup) {
      (void)rename(bakname, fname);
    }
    emsg("Can't open file for writing!");
    return FALSE;
  }

  if (start == NULL || start->linep == NULL) {
    p = Filemem;
  } else {
    p = start;
  }

  lines = 0;
  nchars = 0;
  do {
    fprintf(f, "%s\n", p->linep->s);
    nchars += (long)strlen(p->linep->s) + 1;
    lines++;

    if (end != NULL && end->linep != NULL) {
      if (end->linep == p->linep) {
        break;
      }
    }
  } while ((p = nextline(p)) != NULL);

  fclose(f);

  if (had_backup && !P(P_BK)) {
    (void)remove(bakname);
  }

  snprintf(IObuff, IOSIZE, "\"%s\" %d line%s, %ld character%s", fname, lines,
           (lines != 1) ? "s" : "", nchars, (nchars != 1) ? "s" : "");
  msg(IObuff);
  UNCHANGED;

  return TRUE;
}
