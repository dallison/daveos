/*
 * STEVIE - line navigation helpers.
 */

#include "stevie.h"

LPtr *nextline(LPtr *curr) {
  static LPtr next;

  if (curr != NULL) {
    if (curr->linep->next != Fileend->linep) {
      next.index = 0;
      next.linep = curr->linep->next;
      return &next;
    }
  }
  return NULL;
}

LPtr *prevline(LPtr *curr) {
  static LPtr prev;

  if (curr != NULL) {
    if (curr->linep->prev != Filetop->linep) {
      prev.index = 0;
      prev.linep = curr->linep->prev;
      return &prev;
    }
  }
  return NULL;
}

void coladvance(LPtr *p, int want_col) {
  char c;
  int col;
  int incr;

  if (gchar(p) != NUL) {
    for (col = 0; want_col > 0;) {
      c = gchar(p);
      if (c == TAB && !P(P_LS)) {
        incr = P(P_TS) - (col % P(P_TS));
      } else {
        incr = chars[(unsigned char)c].ch_size;
      }
      want_col -= incr;
      col += incr;

      if (inc(p)) {
        dec(p);
        break;
      }
    }
  }
}
