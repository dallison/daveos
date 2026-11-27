/*
 * STEVIE - screen refresh and scrolling routines.
 */

#include "stevie.h"

void s_cursor_off(void) { outstr(T_CI); }

void s_cursor_on(void) { outstr(T_CV); }

static void screen_ins(int row, int nlines, int total_rows) {
  int i;

  if (nlines < 1 || (row + nlines) > total_rows) {
    return;
  }

  for (i = 0; i < nlines; i++) {
    windgoto(row, 0);
    outstr(T_IL);
  }

  windgoto(total_rows - 1, 0);
  outstr(T_EL);
}

static void screen_del(int row, int nlines, int total_rows) {
  int i;

  if (nlines < 1 || (row + nlines) > total_rows) {
    return;
  }

  windgoto(total_rows - 1, 0);
  outstr(T_EL);

  for (i = 0; i < nlines; i++) {
    windgoto(row, 0);
    outstr(T_DL);
  }
}

static void screen_refresh(int type) {
  char *ptr;
  int total_rows;
  int row;
  int col;
  LINE *memp;
  LPtr start;
  bool_t off_top;
  bool_t done;
  bool_t didline;
  int lno = 0;
  int idx;
  int i;
  int j;

  if (NumLineSizes <= 0) {
    type = NOT_VALID;
  }

  if (!RedrawingDisabled) {
    s_cursor_off();
  }

  off_top = FALSE;
  idx = 0;
  row = 0;
  total_rows = Rows - 1;
  memp = Topchar->linep;

  if ((type == VALID) || (type == VALID_TO_CURSCHAR)) {
    j = -1;
    for (i = 0; i < NumLineSizes; i++) {
      if (LinePointers[i] == memp) {
        j = i;
        break;
      }
      row += LineSizes[i];
    }
    if (j == -1) {
      if (memp->next == LinePointers[0]) {
        i = plines(Topchar->linep->s);
        if (i < total_rows) {
          off_top = TRUE;
          for (idx = NumLineSizes; idx > 0; idx--) {
            LinePointers[idx] = LinePointers[idx - 1];
            LineSizes[idx] = LineSizes[idx - 1];
          }
          LineSizes[idx] = (char)i;
          if (!RedrawingDisabled) {
            screen_ins(0, i, Rows);
          }
        }
      }
      row = 0;
    } else if (j == 0 && type == VALID) {
      if (!RedrawingDisabled) {
        s_cursor_on();
      }
      return;
    } else {
      if (!RedrawingDisabled) {
        screen_del(0, row, Rows);
      }
      row = 0;
      for (;;) {
        LineSizes[idx] = LineSizes[j];
        LinePointers[idx] = LinePointers[j];

        if (type == VALID_TO_CURSCHAR) {
          if (LinePointers[idx] == Curschar->linep) {
            memp = LinePointers[idx];
            break;
          }
        }
        j++;
        if (j >= NumLineSizes) {
          memp = LinePointers[idx];
          if (memp->next != Fileend->linep) {
            row += LineSizes[idx];
            idx++;
            memp = memp->next;
          }
          break;
        }
        row += LineSizes[idx];
        idx++;
      }
    }
  }
  if (P(P_NU)) {
    start.linep = memp;
    start.index = 0;
    lno = cntllines(Filemem, &start);
  }
  didline = TRUE;
  done = FALSE;

  for (;;) {
    ptr = format_line(memp->s, &col);
    i = 1 + ((col - 1) / Columns);
    if ((row + i) <= total_rows) {
      LinePointers[idx] = memp;
      LineSizes[idx++] = (char)i;
      if (!RedrawingDisabled) {
        windgoto(row, 0);

        if (P(P_NU)) {
          outstr(mkline(lno++));
        }
        outstr(ptr);

        j = col;
        col %= Columns;
        if ((col != 0) || (j == 0)) {
#ifdef T_END_L
          windgoto(row + i - 1, col);
          outstr(T_END_L);
#else
          for (; col < Columns; col++) {
            outchar(' ');
          }
#endif
        }
      }
      row += i;
      if (memp->next != Fileend->linep) {
        memp = memp->next;
      } else {
        done = TRUE;
        break;
      }
      if (off_top) {
        break;
      }
    } else {
      didline = FALSE;
      break;
    }
  }

  if (off_top && !done) {
    row = 0;
    for (idx = 0; idx <= NumLineSizes && row < total_rows; idx++) {
      row += LineSizes[idx];
    }

    idx--;

    if (row < total_rows) {
      if (LinePointers[idx]->next == Fileend->linep) {
        done = TRUE;
      }
      idx++;
    } else if (row > total_rows) {
      row -= LineSizes[idx];
      didline = FALSE;
      memp = LinePointers[idx];
    } else {
      didline = TRUE;
      memp = LinePointers[idx]->next;
      idx++;
    }
  }
  NumLineSizes = idx;

  if (done && didline) {
    ptr = "~\r\n";
  } else {
    ptr = "@\r\n";
  }

  if (!RedrawingDisabled) {
    if (row < total_rows) {
#ifdef T_END_D
      windgoto(row, 0);
      outstr(T_END_D);
#else
      screen_del(row, total_rows - row, Rows);
      windgoto(row, 0);
#endif
    }
    for (; row < total_rows; row++) {
      outstr(ptr);
    }

    s_cursor_on();
  }
  if (done) {
    *Botchar = *Fileend;
  } else {
    Botchar->linep = memp;
  }
}

void s_refresh(int type) {
  LPtr *p;
  LPtr *pp;
  int i;
  int nlines;
  int refreshed = FALSE;

  if (bufempty()) {
    *Topchar = *Filemem;
    *Curschar = *Filemem;
    screen_refresh(NOT_VALID);
    return;
  }
  if (NumLineSizes < 0) {
    type = NOT_VALID;
  }
  if (type != VALID) {
    screen_refresh(type);
    refreshed = TRUE;
    type = VALID;
  }
  if (LINEOF(Curschar) < LINEOF(Topchar)) {
    nlines = cntllines(Curschar, Topchar);
    *Topchar = *Curschar;
    Topchar->index = 0;
    if (nlines > Rows / 3) {
      p = Topchar;
      for (i = 0; i < Rows / 3; i += plines(p->linep->s)) {
        pp = prevline(p);
        if (pp == NULL) {
          break;
        }
        p = pp;
      }
      *Topchar = *p;
    }
    screen_refresh(VALID);
  } else if (LINEOF(Curschar) >= LINEOF(Botchar)) {
    nlines = cntllines(Botchar, Curschar);
    if (nlines > Rows / 3) {
      p = Curschar;
      for (i = 0; i < (2 * Rows) / 3; i += plines(p->linep->s)) {
        pp = prevline(p);
        if (pp == NULL) {
          break;
        }
        p = pp;
      }
      *Topchar = *p;
    } else {
      scrollup(nlines);
    }
    screen_refresh(VALID);
  } else if (refreshed == FALSE) {
    screen_refresh(type);
  }

  if (LINEOF(Curschar) == LINEOF(Botchar)) {
    pp = nextline(Topchar);
    if (pp != NULL) {
      Topchar->linep = pp->linep;
      screen_refresh(VALID);
    }
  } else if (LINEOF(Curschar) >= LINEOF(Botchar)) {
    nlines = cntllines(Botchar, Curschar);
    if (nlines > Rows / 3) {
      p = Curschar;
      for (i = 0; i < (2 * Rows) / 3; i += plines(p->linep->s)) {
        pp = prevline(p);
        if (pp == NULL) {
          break;
        }
        p = pp;
      }
      *Topchar = *p;
    } else {
      scrollup(nlines);
    }
    screen_refresh(VALID);
  }
}

void s_clear(void) {
  outstr(T_ED);
  S_NOT_VALID;
}

void Update_Botchar(void) {
  int row = 0;
  int total_rows = Rows - 1;
  LINE *memp = Topchar->linep;
  int i;

  for (;;) {
    i = plines(memp->s);
    if ((row + i) <= total_rows) {
      row += i;
      memp = memp->next;
      if (memp == Fileend->linep) {
        break;
      }
    } else {
      break;
    }
  }
  Botchar->linep = memp;
  MustUpdateBotchar = FALSE;
}
