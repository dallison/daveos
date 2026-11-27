/*
 * STEVIE - cursor row/column calculation and single-line update.
 */

#include "stevie.h"

static int Cline_size;
static int Cline_row;

static void updateline(void) {
  char *ptr;
  int col;
  int size;
  int j;

  if (RedrawingDisabled) {
    return;
  }

  ptr = format_line(Curschar->linep->s, &col);

  size = 1 + ((col - 1) / Columns);
  if (Cline_size == size) {
    s_cursor_off();
    windgoto(Cline_row, 0);
    if (P(P_NU)) {
      outstr(mkline(cntllines(Filemem, Curschar)));
    }
    outstr(ptr);

    j = col;
    col %= Columns;
    if ((col != 0) || (j == 0)) {
#ifdef T_END_L
      windgoto(Cline_row + size - 1, col);
      outstr(T_END_L);
#else
      for (; col < Columns; col++) {
        outchar(' ');
      }
#endif
    }
    s_cursor_on();
  } else {
    s_refresh(VALID_TO_CURSCHAR);
  }
}

void cursupdate(int type) {
  unsigned char c = NUL;
  int incr = 0;
  int i;
  int didincr = FALSE;

  if (MustUpdateBotchar == TRUE) {
    Update_Botchar();
  }

  if (NumLineSizes < 0) {
    s_refresh(NOT_VALID);
  } else {
    if (LineNotValid == TRUE) {
      updateline();
    }

    if (type != UPDATE_CURSOR) {
      s_refresh(type);
    } else if (ValidToCurschar == TRUE) {
      s_refresh(VALID_TO_CURSCHAR);
    } else if (CheckTopcharAndBotchar == TRUE) {
      s_refresh(VALID);
    }
  }

  CheckTopcharAndBotchar = FALSE;
  MustUpdateBotchar = FALSE;
  ValidToCurschar = FALSE;
  LineNotValid = FALSE;

  Cursrow = Curscol = Cursvcol = i = 0;
  for (i = 0; i < NumLineSizes; i++) {
    if (LinePointers[i] == Curschar->linep) {
      break;
    }
    Cursrow += LineSizes[i];
  }

  if (P(P_NU)) {
    Curscol = 8;
  }

  Cline_row = Cursrow;
  Cline_size = (i < Rows) ? LineSizes[i] : 1;

  for (i = 0; i <= Curschar->index; i++) {
    c = (unsigned char)Curschar->linep->s[i];
    if (c == TAB && !P(P_LS)) {
      incr = P(P_TS) - (Cursvcol % P(P_TS));
    } else {
      incr = chars[c].ch_size;
    }
    Curscol += incr;
    Cursvcol += incr;
    if (Curscol >= Columns) {
      Curscol -= Columns;
      Cursrow++;
      didincr = TRUE;
    } else {
      didincr = FALSE;
    }
  }
  if (didincr) {
    Cursrow--;
  }

  if (c == TAB && State == NORMAL && !P(P_LS)) {
    Curscol--;
    Cursvcol--;
  } else {
    Curscol -= incr;
    Cursvcol -= incr;
  }
  if (Curscol < 0) {
    Curscol += Columns;
  }

  if (set_want_col) {
    Curswant = Cursvcol;
    set_want_col = FALSE;
  }
}
