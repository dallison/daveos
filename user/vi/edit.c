/*
 * STEVIE - main editor loop and cursor motion helpers.
 */

#include "stevie.h"

bool_t did_ai = FALSE;

static int replace_num;

void edit(void) {
  char c;
  bool_t literal_next_flag = FALSE;
  char *replace_line = NULL;
  char *ptr;
  int len = 0;

  Prenum = 0;

  *Topchar = *Filemem;
  *Curschar = *Filemem;
  Cursrow = Curscol = 0;

  for (;;) {
    if (!RedrawingDisabled) {
      cursupdate(UPDATE_CURSOR);
      windgoto(Cursrow, Curscol);
    }
    c = vgetc();

    if (State == NORMAL) {
      if (stevie_isascii((unsigned char)c)) {
        if ((Prenum > 0 && isdigit((unsigned char)c)) ||
            (isdigit((unsigned char)c) && c != '0')) {
          Prenum = Prenum * 10 + (c - '0');
          continue;
        }
      }
      normal(c);
      if (State == INSERT && last_command == 'R') {
        ptr = Curschar->linep->s + Curschar->index;
        len = (int)strlen(ptr) + 1;
        replace_line = NULL;
        replace_num = 0;
        if (len > 1) {
          replace_line = alloc((unsigned)len);
          if (replace_line != NULL) {
            strcpy(replace_line, ptr);
          }
        }
      }
      Prenum = 0;
    } else {
      if (c == CTRL('V') && !literal_next_flag) {
        literal_next_flag = TRUE;
        outchar('^');
        continue;
      }
      if (literal_next_flag) {
        literal_next_flag = FALSE;
        outchar('\b');
        if (c != NL) {
          did_ai = FALSE;
          insertchar(c);
          continue;
        }
      }
      switch ((unsigned char)c) {
        case ESC:
        doESCkey:
          if (did_ai) {
            Curschar->linep->s[0] = NUL;
            Curschar->index = 0;
            did_ai = FALSE;
          }
          set_want_col = TRUE;

          if (Curschar->index != 0) {
            if (gchar(Curschar) == NUL) {
              dec(Curschar);
            } else if (Insbuffptr != NULL) {
              dec(Curschar);
            }
          }
          State = NORMAL;
          msg("");

          if (!UndoInProgress) {
            int n;
            char *p;

            if (last_command == 'o') {
              AppendToUndobuff(UNDO_SHIFTJ_STR);
            }

            if (Insbuffptr != NULL) {
              if (last_command == 'O') {
                AppendToUndobuff("0");
              }
              AppendToRedobuff(Insbuff);
              AppendToUndoUndobuff(Insbuff);
              n = 0;
              for (p = Insbuff; *p != NUL; p++) {
                if (*p == NL) {
                  if (n) {
                    AppendNumberToUndobuff(n);
                    AppendToUndobuff("dl");
                    n = 0;
                  }
                  AppendToUndobuff(UNDO_SHIFTJ_STR);
                } else {
                  n++;
                }
              }
              if (n) {
                AppendNumberToUndobuff(n);
                AppendToUndobuff("dl");
              }
            }
            if (last_command == 'c') {
              AppendToUndobuff(mkstr(last_command_char));
              AppendToUndobuff(Yankbuff);
              AppendToUndobuff(ESC_STR);
            }
            AppendToRedobuff(ESC_STR);
            AppendToUndoUndobuff(ESC_STR);
            if (last_command == 'O') {
              AppendToUndobuff(UNDO_SHIFTJ_STR);
            }

            if (last_command == 'R' && replace_line != NULL) {
              if (replace_num > 0) {
                if (replace_num < len) {
                  AppendToUndobuff("i");
                  replace_line[replace_num] = '\0';
                } else {
                  AppendToUndobuff("a");
                }
                AppendToUndobuff(replace_line);
                AppendToUndobuff(ESC_STR);
                free(replace_line);
                replace_line = NULL;
              }
            }
          }
          break;

        case CTRL('D'):
        case BS:
        case 127:
          if (Curschar->linep == Insstart->linep &&
              Curschar->index <= Insstart->index) {
            beep();
            break;
          }
          if (Curschar->linep != Insstart->linep && Curschar->index <= 0) {
            beep();
            break;
          }
          did_ai = FALSE;
          dec(Curschar);
          delchar(TRUE, FALSE);
          AppendToInsbuff(BS_STR);
          if (!RedrawingDisabled) {
            S_LINE_NOT_VALID;
          }
          break;

        case CR:
        case NL:
          AppendToInsbuff(NL_STR);
          if (!OpenForward(!RedrawingDisabled)) {
            goto doESCkey;
          }
          break;

        default:
          /* Do not insert synthetic special keycodes (>= 0x80) as text. */
          if ((unsigned char)c >= 0x80) {
            beep();
            break;
          }
          did_ai = FALSE;
          insertchar(c);
          break;
      }
    }
  }
}

#define ISSPECIAL(c) \
  ((c) == BS || (c) == NL || (c) == CR || (c) == ESC || (unsigned char)(c) >= 0x80)

void insertchar(char c) {
  if (anyinput() && (last_command != 'R' || (gchar(Curschar) == NUL))) {
    char p[MAX_COLUMNS + 1];
    int i;

    p[0] = c;
    i = 1;
    c = vpeekc();
    while (!ISSPECIAL(c) && anyinput() && (i < MAX_COLUMNS)) {
      p[i++] = vgetc();
      c = vpeekc();
    }
    p[i] = '\0';
    insstr(p);
    replace_num += i;
    AppendToInsbuff(p);
  } else {
    inschar(c);
    replace_num++;
    AppendToInsbuff(mkstr(c));
  }

  if (!RedrawingDisabled) {
    S_LINE_NOT_VALID;
  }
}

void getout(int r) {
  windgoto(Rows - 1, 0);
  outstr(T_EL);
  outchar('\r');
  outchar('\n');
  windexit(r);
}

void scrolldown(int nlines) {
  LPtr *p;

  S_MUST_UPDATE_BOTCHAR;
  S_CHECK_TOPCHAR_AND_BOTCHAR;

  while (nlines--) {
    p = prevline(Topchar);
    if (p == NULL) {
      break;
    }
    Topchar->linep = p->linep;
  }
}

void scrollup(int nlines) {
  LPtr *p;

  S_MUST_UPDATE_BOTCHAR;
  S_CHECK_TOPCHAR_AND_BOTCHAR;

  while (nlines--) {
    p = nextline(Topchar);
    if (p == NULL) {
      break;
    }
    Topchar->linep = p->linep;
  }
}

bool_t oneright(void) {
  set_want_col = TRUE;

  switch (inc(Curschar)) {
    case 0:
      return TRUE;

    case 1:
      dec(Curschar);
      /* FALLTHROUGH */
    case -1:
      return FALSE;
  }
  return FALSE;
}

bool_t oneleft(void) {
  set_want_col = TRUE;

  switch (dec(Curschar)) {
    case 0:
      return TRUE;

    case 1:
      inc(Curschar);
      /* FALLTHROUGH */
    case -1:
      return FALSE;
  }
  return FALSE;
}

void beginline(bool_t flag) {
  while (oneleft()) {
  }
  if (flag) {
    while (isspace((unsigned char)gchar(Curschar)) && oneright()) {
    }
  }
  set_want_col = TRUE;
}

bool_t oneup(int n) {
  int k;

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  for (k = 0; k < n; k++) {
    if (Curschar->linep->prev == Filetop->linep) {
      return k > 0 ? TRUE : FALSE;
    }
    Curschar->linep = Curschar->linep->prev;
  }

  Curschar->index = 0;
  coladvance(Curschar, Curswant);
  return TRUE;
}

bool_t onedown(int n) {
  int k;

  S_CHECK_TOPCHAR_AND_BOTCHAR;

  for (k = 0; k < n; k++) {
    if (Curschar->linep->next == Fileend->linep) {
      return k > 0 ? TRUE : FALSE;
    }
    Curschar->linep = Curschar->linep->next;
  }

  Curschar->index = 0;
  coladvance(Curschar, Curswant);
  return TRUE;
}
