/*
 * STEVIE - normal-mode command dispatcher and operators.
 */

#include "stevie.h"

static void doshift(int op);
static void dodelete(bool_t redraw, bool_t setup_for_undo, bool_t try_to_yank);
static void doput(int dir);
static void dochange(void);
static void startinsert(int startln);
static bool_t dojoin(bool_t leading_space, bool_t strip_leading_spaces);
static bool_t doyank(void);

#define IDCHAR(c) \
  (isalpha((unsigned char)(c)) || isdigit((unsigned char)(c)) || (c) == '_')

/* Operators */
#define NOP 0
#define DELETE 1
#define YANK 2
#define CHANGE 3
#define LSHIFT 4
#define RSHIFT 5

#define CLEAROP (op_pending = NOP)

static int op_pending = NOP;

/* Motion types */
#define MBAD (-1)
#define MCHAR 0
#define MLINE 1

static int mtype;
static bool_t mincl;
static int ybtype = MBAD;
static int ybcrossline = FALSE;

static LPtr startop;
static int opnum = 0;

#define DEFAULT1(x) (((x) == 0) ? 1 : (x))

void normal(char c) {
  char *p;
  int n;
  int nn;
  bool_t flag = FALSE;
  int type = 0;
  int dir = FORWARD;
  char nchar = NUL;
  bool_t finish_op;
  LPtr temp_Curschar;

  last_command = NUL;
  finish_op = (op_pending != NOP);

  if (finish_op) {
    if (opnum != 0) {
      Prenum = opnum;
    }
  } else {
    opnum = 0;
  }

  switch ((unsigned char)c) {
    case K_HELP:
      CLEAROP;
      if (help()) {
        s_clear();
      }
      break;

    case CTRL('L'):
      CLEAROP;
      s_clear();
      break;

    case CTRL('D'):
      CLEAROP;
      if (Prenum) {
        P(P_SS) = (Prenum > Rows - 1) ? Rows - 1 : Prenum;
      }
      scrollup((P(P_SS) < Rows) ? P(P_SS) : Rows - 1);
      onedown((P(P_SS) < Rows) ? P(P_SS) : Rows - 1);
      break;

    case CTRL('U'):
      CLEAROP;
      if (Prenum) {
        P(P_SS) = (Prenum > Rows - 1) ? Rows - 1 : Prenum;
      }
      scrolldown((P(P_SS) < Rows) ? P(P_SS) : Rows - 1);
      oneup((P(P_SS) < Rows) ? P(P_SS) : Rows - 1);
      break;

    case CTRL('F'):
    case K_PGDN:
      CLEAROP;
      if (nextline(Topchar) == NULL) {
        beep();
        break;
      }
      Prenum = DEFAULT1(Prenum);
      while (Prenum > 0) {
        *Curschar = *prevline(Botchar);
        *Topchar = *Curschar;
        Topchar->index = 0;
        Update_Botchar();
        Prenum--;
      }
      beginline(TRUE);
      s_clear();
      break;

    case CTRL('B'):
    case K_PGUP:
      CLEAROP;
      if (prevline(Topchar) == NULL) {
        beep();
        break;
      }
      Prenum = DEFAULT1(Prenum);
      while (Prenum > 0) {
        *Curschar = *Topchar;
        n = Rows - 1;
        {
          LPtr *lp = Curschar;
          int l = 0;

          while ((l < n) && (lp != NULL)) {
            l += plines(lp->linep->s);
            *Topchar = *lp;
            lp = prevline(lp);
          }
        }
        Topchar->index = 0;
        Prenum--;
      }
      beginline(TRUE);
      s_clear();
      break;

    case CTRL('E'):
      CLEAROP;
      scrollup(DEFAULT1(Prenum));
      if (LINEOF(Curschar) < LINEOF(Topchar)) {
        Curschar->linep = Topchar->linep;
      }
      break;

    case CTRL('Y'):
      CLEAROP;
      scrolldown(DEFAULT1(Prenum));
      Update_Botchar();
      if (LINEOF(Curschar) >= LINEOF(Botchar)) {
        LPtr *lp = prevline(Botchar);
        if (lp == NULL) {
          lp = Topchar;
        }
        Curschar->linep = lp->linep;
      }
      break;

    case 'z':
      CLEAROP;
      S_CHECK_TOPCHAR_AND_BOTCHAR;
      switch (vgetc()) {
        case NL:
        case CR:
          *Topchar = *Curschar;
          Topchar->index = 0;
          break;

        case '.':
          n = Rows / 2;
          goto dozcmd;

        case '-':
          n = Rows - 1;
        dozcmd: {
          LPtr *lp = Curschar;
          int l = 0;

          while ((l < n) && (lp != NULL)) {
            l += plines(lp->linep->s);
            *Topchar = *lp;
            lp = prevline(lp);
          }
        }
          Topchar->index = 0;
          break;

        default:
          beep();
          break;
      }
      break;

    case CTRL('G'):
      CLEAROP;
      fileinfo();
      break;

    case 'g':
      CLEAROP;
      if (vgetc() != 'g') {
        beep();
        break;
      }
      /* gg — go to first line (or Prenum), like vim. */
      if (Prenum == 0) {
        Prenum = 1;
      }
      /* FALLTHROUGH */
    case 'G':
      mtype = MLINE;
      *Curschar = *gotoline(Prenum);
      if (!UndoInProgress) {
        beginline(TRUE);
        S_CHECK_TOPCHAR_AND_BOTCHAR;
      }
      break;

    case 'H':
      mtype = MLINE;
      *Curschar = *Topchar;
      for (n = Prenum; n && onedown(1); n--) {
      }
      beginline(TRUE);
      break;

    case 'M':
      mtype = MLINE;
      *Curschar = *Topchar;
      for (n = 0; n < Rows / 2 && onedown(1); n++) {
      }
      beginline(TRUE);
      break;

    case 'L':
      mtype = MLINE;
      *Curschar = *prevline(Botchar);
      for (n = Prenum; n && oneup(1); n--) {
      }
      beginline(TRUE);
      break;

    case 'l':
    case K_RARROW:
    case ' ':
      mtype = MCHAR;
      mincl = FALSE;
      n = DEFAULT1(Prenum);
      while (n--) {
        if (!oneright()) {
          if (op_pending != DELETE && op_pending != CHANGE) {
            beep();
          } else {
            if (lineempty(Curschar)) {
              CLEAROP;
              beep();
            } else {
              mincl = TRUE;
            }
          }
          break;
        }
      }
      set_want_col = TRUE;
      break;

    case 'h':
    case K_LARROW:
    case CTRL('H'):
    case 127:
      mtype = MCHAR;
      mincl = FALSE;
      Prenum = DEFAULT1(Prenum);
      n = Prenum;
      while (n--) {
        if (!oneleft()) {
          if (op_pending != DELETE && op_pending != CHANGE) {
            beep();
          } else if (Prenum == 1) {
            CLEAROP;
            beep();
          }
          break;
        }
      }
      set_want_col = TRUE;
      break;

    case '-':
      flag = TRUE;
      /* FALLTHROUGH */
    case 'k':
    case K_UARROW:
    case CTRL('P'):
      mtype = MLINE;
      if (!oneup(DEFAULT1(Prenum))) {
        CLEAROP;
        beep();
      } else if (flag) {
        beginline(TRUE);
      }
      break;

    case '+':
    case CR:
    case NL:
      flag = TRUE;
      /* FALLTHROUGH */
    case 'j':
    case K_DARROW:
    case CTRL('N'):
      mtype = MLINE;
      if (!onedown(DEFAULT1(Prenum))) {
        CLEAROP;
        beep();
      } else if (flag) {
        beginline(TRUE);
      }
      break;

    case '_':
    lineop:
      mtype = MLINE;
      if (!onedown(DEFAULT1(Prenum) - 1)) {
        CLEAROP;
        beep();
      } else {
        beginline(TRUE);
      }
      break;

    case '|':
      mtype = MCHAR;
      mincl = TRUE;
      beginline(FALSE);
      if (Prenum > 0) {
        coladvance(Curschar, Prenum - 1);
      }
      Curswant = Prenum - 1;
      break;

    case CTRL(']'):
      CLEAROP;
      {
        char ch;
        LPtr save = *Curschar;

        ch = gchar(Curschar);
        while (IDCHAR(ch)) {
          if (!oneleft()) {
            break;
          }
          ch = gchar(Curschar);
        }
        if (!IDCHAR(ch)) {
          oneright();
        }

        stuffReadbuff(":ta ");
        ch = gchar(Curschar);
        while (IDCHAR(ch)) {
          stuffReadbuff(mkstr(ch));
          if (!oneright()) {
            break;
          }
          ch = gchar(Curschar);
        }
        stuffReadbuff("\n");
        *Curschar = save;
      }
      break;

    case '%':
      S_CHECK_TOPCHAR_AND_BOTCHAR;
      mtype = MCHAR;
      mincl = TRUE;
      {
        LPtr *pos = showmatch();
        if (pos == NULL) {
          CLEAROP;
          beep();
        } else {
          setpcmark();
          *Curschar = *pos;
          set_want_col = TRUE;
        }
      }
      break;

    case 'B':
      type = 1;
      /* FALLTHROUGH */
    case 'b':
      mtype = MCHAR;
      mincl = FALSE;
      set_want_col = TRUE;
      for (n = DEFAULT1(Prenum); n > 0; n--) {
        LPtr *pos;

        if ((Curschar->linep->prev == Filetop->linep) &&
            (Curschar->index == 0)) {
          CLEAROP;
          beep();
          break;
        }
        pos = bck_word(Curschar, type);
        if (pos == NULL) {
          CLEAROP;
          beep();
          *Curschar = *gotoline(1);
        } else {
          *Curschar = *pos;
        }
      }
      break;

    case 'W':
      type = 1;
      /* FALLTHROUGH */
    case 'w':
      if (op_pending == CHANGE) {
        goto do_e_cmd;
      }
      mtype = MCHAR;
      mincl = FALSE;
      set_want_col = TRUE;
      for (n = DEFAULT1(Prenum); n > 0; n--) {
        LPtr *pos = fwd_word(Curschar, type);
        if (pos == NULL) {
          CLEAROP;
          beep();
          break;
        } else {
          *Curschar = *pos;
        }
      }
      if (op_pending == DELETE && DEFAULT1(Prenum) == 1) {
        if (LINEOF(&startop) != LINEOF(Curschar)) {
          *Curschar = startop;
          while (oneright()) {
          }
          mincl = TRUE;
        }
      }
      break;

    case 'E':
      type = 1;
      /* FALLTHROUGH */
    case 'e':
    do_e_cmd:
      mtype = MCHAR;
      mincl = TRUE;
      set_want_col = TRUE;
      if (c == 'e' || c == 'E') {
        if (inc(Curschar) == -1) {
          CLEAROP;
          beep();
          break;
        }
      }
      for (n = DEFAULT1(Prenum); n > 0; n--) {
        LPtr *pos = end_word(Curschar, type);
        if (pos == NULL) {
          CLEAROP;
          beep();
          break;
        } else {
          *Curschar = *pos;
        }
      }
      break;

    case '$':
    case K_END:
      mtype = MCHAR;
      mincl = TRUE;
      while (oneright()) {
      }
      Curswant = 999;
      break;

    case '^':
      flag = TRUE;
      /* FALLTHROUGH */
    case '0':
    case K_HOME:
      mtype = MCHAR;
      mincl = TRUE;
      beginline(flag);
      break;

    case 'R':
      ResetBuffers();
      AppendToRedobuff("R");
      CLEAROP;
      n = RowNumber(Curschar);
      AppendPositionToUndobuff(Curschar->index, n);
      AppendPositionToUndoUndobuff(Curschar->index, n);
      AppendToUndoUndobuff("R");

      last_command = 'R';
      startinsert(FALSE);
      break;

    case 'A':
      set_want_col = TRUE;
      while (oneright()) {
      }
      ResetBuffers();
      AppendToRedobuff("A");
      goto doAPPENDcmd;

    case 'a':
      ResetBuffers();
      AppendToRedobuff("a");

    doAPPENDcmd:
      CLEAROP;
      n = RowNumber(Curschar);
      AppendPositionToUndoUndobuff(Curschar->index, n);
      AppendToUndoUndobuff("a");

      if (!lineempty(Curschar)) {
        inc(Curschar);
      }

      n = RowNumber(Curschar);
      AppendPositionToUndobuff(Curschar->index, n);

      startinsert(FALSE);
      break;

    case 'I':
      beginline(TRUE);
      ResetBuffers();
      AppendToRedobuff("I");
      goto doINSERTcmd;

    case 'i':
    case K_INSERT:
      ResetBuffers();
      AppendToRedobuff("i");

    doINSERTcmd:
      CLEAROP;
      n = RowNumber(Curschar);
      AppendPositionToUndobuff(Curschar->index, n);
      AppendPositionToUndoUndobuff(Curschar->index, n);
      AppendToUndoUndobuff("i");

      startinsert(FALSE);
      break;

    case 'o':
      CLEAROP;
      ResetBuffers();

      n = RowNumber(Curschar);
      AppendToRedobuff("o");
      AppendPositionToUndobuff(Curschar->index, n);
      AppendPositionToUndoUndobuff(Curschar->index, n);
      AppendToUndoUndobuff("o");

      if (OpenForward(!RedrawingDisabled)) {
        startinsert(TRUE);
      }
      last_command = 'o';
      break;

    case 'O':
      CLEAROP;
      ResetBuffers();

      n = RowNumber(Curschar);
      AppendToRedobuff("O");
      AppendPositionToUndobuff(Curschar->index, n);
      AppendPositionToUndoUndobuff(Curschar->index, n);
      AppendToUndoUndobuff("O");

      if (OpenBackward(!RedrawingDisabled)) {
        startinsert(TRUE);
      }
      last_command = 'O';
      break;

    case 'd':
      if (op_pending == DELETE) {
        goto lineop;
      }
      if (Prenum != 0) {
        opnum = Prenum;
      }
      startop = *Curschar;
      op_pending = DELETE;
      break;

    case 'x':
    case K_DEL:
      if (Prenum) {
        stuffnumReadbuff(Prenum);
      }
      stuffReadbuff("dl");
      break;

    case 'X':
      if (Prenum) {
        stuffnumReadbuff(Prenum);
      }
      stuffReadbuff("dh");
      break;

    case 'D':
      stuffReadbuff("d$");
      break;

    case 'Y':
      if (Prenum) {
        stuffnumReadbuff(Prenum);
      }
      stuffReadbuff("yy");
      break;

    case 'C':
      stuffReadbuff("c$");
      break;

    case 'c':
      if (op_pending == CHANGE) {
        CLEAROP;
        stuffReadbuff("0c$");
        break;
      }
      if (Prenum != 0) {
        opnum = Prenum;
      }
      startop = *Curschar;
      op_pending = CHANGE;
      break;

    case 'y':
      if (op_pending == YANK) {
        goto lineop;
      }
      if (Prenum != 0) {
        opnum = Prenum;
      }
      startop = *Curschar;
      op_pending = YANK;
      break;

    case (unsigned char)ENABLE_REDRAWING:
      RedrawingDisabled = FALSE;
      S_NOT_VALID;
      break;

    case 'p':
      if (Yankbuffptr != NULL) {
        doput(FORWARD);
        stuffReadbuff(ENABLE_REDRAWING_STR);
        RedrawingDisabled = TRUE;
      } else {
        beep();
      }
      break;

    case 'P':
      if (Yankbuffptr != NULL) {
        doput(BACKWARD);
        stuffReadbuff(ENABLE_REDRAWING_STR);
        RedrawingDisabled = TRUE;
      } else {
        beep();
      }
      break;

    case '>':
      if (op_pending == RSHIFT) {
        goto lineop;
      }
      if (op_pending == LSHIFT) {
        CLEAROP;
        beep();
        break;
      }
      if (Prenum != 0) {
        opnum = Prenum;
      }
      startop = *Curschar;
      op_pending = RSHIFT;
      break;

    case '<':
      if (op_pending == LSHIFT) {
        goto lineop;
      }
      if (op_pending == RSHIFT) {
        CLEAROP;
        beep();
        break;
      }
      if (Prenum != 0) {
        opnum = Prenum;
      }
      startop = *Curschar;
      op_pending = LSHIFT;
      break;

    case 's':
      if (Prenum) {
        stuffnumReadbuff(Prenum);
      }
      stuffReadbuff("cl");
      break;

    case '?':
    case '/':
    case ':':
      CLEAROP;
      readcmdline(c, NULL);
      break;

    case 'n':
      mtype = MCHAR;
      mincl = FALSE;
      set_want_col = TRUE;
      if (!repsearch(0)) {
        CLEAROP;
        beep();
      }
      break;

    case 'N':
      mtype = MCHAR;
      mincl = FALSE;
      set_want_col = TRUE;
      if (!repsearch(1)) {
        CLEAROP;
        beep();
      }
      break;

    case 'T':
      dir = BACKWARD;
      /* FALLTHROUGH */
    case 't':
      type = 1;
      goto docsearch;

    case 'F':
      dir = BACKWARD;
      /* FALLTHROUGH */
    case 'f':
    docsearch:
      mtype = MCHAR;
      mincl = TRUE;
      set_want_col = TRUE;
      if ((nchar = vgetc()) == ESC) {
        break;
      }
      if (!searchc(nchar, dir, type)) {
        CLEAROP;
        beep();
      }
      break;

    case ',':
      flag = 1;
      /* FALLTHROUGH */
    case ';':
      mtype = MCHAR;
      mincl = TRUE;
      set_want_col = TRUE;
      if (!crepsearch(flag)) {
        CLEAROP;
        beep();
      }
      break;

    case '[':
      dir = BACKWARD;
      /* FALLTHROUGH */
    case ']':
      mtype = MLINE;
      set_want_col = TRUE;
      if (vgetc() != c) {
        CLEAROP;
        beep();
        break;
      }
      if (!findfunc(dir)) {
        CLEAROP;
        beep();
      }
      break;

    case 'm':
      CLEAROP;
      if (!setmark(vgetc())) {
        beep();
      }
      break;

    case '\'':
      flag = TRUE;
      /* FALLTHROUGH */
    case '`':
      S_CHECK_TOPCHAR_AND_BOTCHAR;
      {
        LPtr mtmp;
        LPtr *mark = getmark(vgetc());

        if (mark == NULL) {
          CLEAROP;
          beep();
        } else {
          mtmp = *mark;
          setpcmark();
          *Curschar = mtmp;
          if (flag) {
            beginline(TRUE);
          }
        }
        mtype = flag ? MLINE : MCHAR;
        mincl = TRUE;
        set_want_col = TRUE;
      }
      break;

    case 'r':
      CLEAROP;
      if (lineempty(Curschar)) {
        beep();
        break;
      }
      if ((nchar = vgetc()) == ESC) {
        break;
      }

      Prenum = DEFAULT1(Prenum);
      n = (int)strlen(Curschar->linep->s) - Curschar->index;
      if (n < Prenum) {
        beep();
        break;
      }
      ResetBuffers();

      nn = RowNumber(Curschar);
      AppendPositionToUndobuff(Curschar->index, nn);
      AppendPositionToUndoUndobuff(Curschar->index, nn);

      while (Prenum > 0) {
        AppendToRedobuff("r");
        AppendToRedobuff(mkstr(nchar));

        AppendToUndobuff("r");
        AppendToUndobuff(mkstr(gchar(Curschar)));

        AppendToUndoUndobuff("r");
        AppendToUndoUndobuff(mkstr(nchar));

        pchar(Curschar, nchar);

        if (Prenum > 1) {
          oneright();
          AppendToRedobuff("l");
          AppendToUndobuff("l");
          AppendToUndoUndobuff("l");
        }
        Prenum--;
      }

      CHANGED;
      S_LINE_NOT_VALID;
      break;

    case '~':
      CLEAROP;
      if (lineempty(Curschar)) {
        beep();
        break;
      }
      ResetBuffers();

      n = RowNumber(Curschar);
      AppendPositionToUndobuff(Curschar->index, n);
      AppendPositionToUndoUndobuff(Curschar->index, n);

      Prenum = DEFAULT1(Prenum);
      if (Prenum > 0) {
        AppendNumberToRedobuff(Prenum);
        AppendNumberToUndobuff(Prenum);
        AppendNumberToUndoUndobuff(Prenum);
      }
      AppendToRedobuff("~");
      AppendToUndobuff("~");
      AppendToUndoUndobuff("~");

      while (Prenum > 0) {
        char ch = gchar(Curschar);
        if (isalpha((unsigned char)ch)) {
          if (islower((unsigned char)ch)) {
            pchar(Curschar, (char)toupper((unsigned char)ch));
          } else {
            pchar(Curschar, (char)tolower((unsigned char)ch));
          }
        }
        if (!oneright()) {
          break;
        }
        Prenum--;
      }

      CHANGED;
      S_LINE_NOT_VALID;
      break;

    case (unsigned char)UNDO_SHIFTJ:
      CLEAROP;
      if (UndoInProgress) {
        (void)dojoin(FALSE, FALSE);
        break;
      }
      goto doSHIFTJcommand;

    case 'J':
      CLEAROP;
    doSHIFTJcommand:
      if (nextline(Curschar) == NULL) {
        beep();
        break;
      }
      ResetBuffers();

      temp_Curschar = *Curschar;
      nn = (int)strlen(Curschar->linep->s);
      if (nn < 0) {
        nn = 0;
      }
      n = RowNumber(&temp_Curschar);

      AppendToRedobuff("J");
      AppendPositionToUndobuff(nn, n);
      AppendPositionToUndoUndobuff(0, n);
      AppendToUndoUndobuff("J");

      if (linewhite(nextline(Curschar))) {
        AppendToUndobuff("a\n");
        if (!dojoin(FALSE, TRUE)) {
          beep();
          break;
        }
      } else if (lineempty(Curschar)) {
        AppendToUndobuff("i\n");
        if (!dojoin(FALSE, TRUE)) {
          beep();
          break;
        }
      } else {
        AppendToUndobuff("dli\n");
        if (!dojoin(TRUE, TRUE)) {
          beep();
          break;
        }
      }

      AppendToUndobuff(ESC_STR);
      AppendPositionToUndobuff(nn, n);
      break;

    case K_CGRAVE:
      CLEAROP;
      stuffReadbuff(":e #\n");
      break;

    case 'Z':
      if (vgetc() != 'Z') {
        beep();
        break;
      }
      if (Changed) {
        if (Filename != NULL) {
          if (!writeit(Filename, NULL, NULL)) {
            return;
          }
        } else {
          emsg("No output file");
          return;
        }
      }
      getout(0);
      break;

    case '.':
      CLEAROP;
      if (Redobuffptr != NULL) {
        stuffReadbuff(Redobuff);
        stuffReadbuff(ENABLE_REDRAWING_STR);
        RedrawingDisabled = TRUE;
      } else {
        beep();
      }
      break;

    case 'u':
    case K_UNDO:
      CLEAROP;
      if (UndoInProgress) {
        p = UndoUndobuff;
        UndoUndobuff = Undobuff;
        Undobuff = p;
        p = UndoUndobuffptr;
        UndoUndobuffptr = Undobuffptr;
        Undobuffptr = p;

        UndoInProgress = FALSE;
        RedrawingDisabled = FALSE;
        S_NOT_VALID;
      } else if (Undobuffptr != NULL) {
        stuffReadbuff(Undobuff);
        stuffReadbuff("u");
        UndoInProgress = TRUE;
        RedrawingDisabled = TRUE;
      } else {
        beep();
      }
      break;

    default:
      CLEAROP;
      beep();
      break;
  }

  if (finish_op) {
    if (op_pending == NOP) {
      return;
    }

    switch (op_pending) {
      case LSHIFT:
      case RSHIFT:
        ResetBuffers();

        n = RowNumber(&startop);
        AppendPositionToUndobuff(startop.index, n);
        AppendPositionToUndoUndobuff(startop.index, n);
        if (Prenum != 0) {
          AppendNumberToRedobuff(Prenum);
          AppendNumberToUndobuff(Prenum);
          AppendNumberToUndoUndobuff(Prenum);
        }
        AppendToRedobuff((op_pending == LSHIFT) ? "<" : ">");
        AppendToUndobuff((op_pending == LSHIFT) ? ">" : "<");
        AppendToUndoUndobuff((op_pending == LSHIFT) ? "<" : ">");
        AppendToRedobuff(mkstr(c));
        if (c == '>') {
          AppendToUndobuff("<");
        } else if (c == '<') {
          AppendToUndobuff(">");
        } else {
          AppendToUndobuff(mkstr(c));
        }
        AppendToUndoUndobuff(mkstr(c));

        doshift(op_pending);
        break;

      case DELETE:
        ResetBuffers();

        n = RowNumber(&startop);
        AppendPositionToUndoUndobuff(startop.index, n);

        if (lt(&startop, Curschar)) {
          temp_Curschar = startop;
        } else {
          temp_Curschar = *Curschar;
        }
        n = RowNumber(&temp_Curschar);
        if (Prenum != 0) {
          AppendNumberToRedobuff(Prenum);
          AppendNumberToUndoUndobuff(Prenum);
        }
        AppendToRedobuff("d");
        AppendToUndoUndobuff("d");
        AppendToRedobuff(mkstr(c));
        AppendToUndoUndobuff(mkstr(c));
        if (nchar != NUL) {
          AppendToRedobuff(mkstr(nchar));
          AppendToUndoUndobuff(mkstr(nchar));
        }
        AppendPositionToUndobuff(temp_Curschar.index, n);

        dodelete(!UndoInProgress, !UndoInProgress, !UndoInProgress);

        AppendPositionToUndobuff(temp_Curschar.index, n);
        break;

      case YANK:
        ResetBuffers();
        if (!doyank()) {
          msg("yank buffer exceeded");
        }
        if (!ybcrossline) {
          *Curschar = startop;
        } else if (lt(&startop, Curschar)) {
          *Curschar = startop;
        }
        break;

      case CHANGE:
        ResetBuffers();

        n = RowNumber(&startop);
        AppendPositionToUndoUndobuff(startop.index, n);

        if (lt(&startop, Curschar)) {
          temp_Curschar = startop;
        } else {
          temp_Curschar = *Curschar;
        }
        n = RowNumber(&temp_Curschar);
        if (mtype == MLINE) {
          AppendPositionToUndobuff(0, n);
        } else {
          AppendPositionToUndobuff(temp_Curschar.index, n);
        }

        if (Prenum != 0) {
          AppendNumberToRedobuff(Prenum);
          AppendNumberToUndoUndobuff(Prenum);
        }
        AppendToRedobuff("c");
        AppendToUndoUndobuff("c");
        AppendToRedobuff(mkstr(c));
        AppendToUndoUndobuff(mkstr(c));
        if (nchar != NUL) {
          AppendToRedobuff(mkstr(nchar));
          AppendToUndoUndobuff(mkstr(nchar));
        }
        dochange();

        last_command = 'c';
        break;

      default:
        beep();
        break;
    }
    op_pending = NOP;
  }
}

static void tabinout(int shift_type, int num) {
  LPtr *p;

  beginline(FALSE);
  while (num-- > 0) {
    beginline(FALSE);
    if (shift_type == RSHIFT) {
      inschar(TAB);
    } else {
      if (gchar(Curschar) == TAB) {
        delchar(TRUE, FALSE);
      }
    }
    if (num > 0) {
      if ((p = nextline(Curschar)) != NULL) {
        *Curschar = *p;
      } else {
        break;
      }
    }
  }
}

static void doshift(int op) {
  LPtr top = startop;
  LPtr bot = *Curschar;
  int nlines;

  if (lt(&bot, &top)) {
    pswap(top, bot);
  }

  nlines = cntllines(&top, &bot);
  *Curschar = top;
  tabinout(op, nlines);

  *Curschar = top;

  if (gchar(Curschar) == NUL && Curschar->index > 0) {
    Curschar->index--;
  }

  if (op == RSHIFT) {
    oneright();
  } else {
    oneleft();
  }

  S_NOT_VALID;

  if (nlines > P(P_RP)) {
    smsg("%d lines %ced", nlines, (op == RSHIFT) ? '>' : '<');
  }
}

static void dodelete(bool_t redraw, bool_t setup_for_undo, bool_t try_to_yank) {
  LPtr top, bot;
  int nlines;
  int n;

  if (try_to_yank) {
    if (!doyank()) {
      msg("yank buffer exceeded: press <y> to confirm");
      if (vgetc() != 'y') {
        emsg("delete aborted");
        *Curschar = startop;
        return;
      }
    }
  }
  top = startop;
  bot = *Curschar;

  if (lt(&bot, &top)) {
    pswap(top, bot);
  }

  *Curschar = top;
  nlines = cntllines(&top, &bot);

  if (mtype == MLINE) {
    if (op_pending == CHANGE) {
      last_command_char = 'a';
      delline(nlines - 1);
      Curschar->index = 0;
      while (delchar(TRUE, FALSE)) {
      }
    } else {
      if ((Filetop->linep->next == top.linep) &&
          (bot.linep->next == Fileend->linep)) {
        last_command_char = 'a';
      } else if (bot.linep->next == Fileend->linep) {
        last_command_char = 'o';
      } else {
        last_command_char = 'O';
      }
      if (setup_for_undo) {
        AppendToUndobuff(mkstr(last_command_char));
      }
      delline(nlines);
    }
  } else if (top.linep == bot.linep) {
    if (!mincl) {
      dec(&bot);
    }

    if (endofline(&bot)) {
      last_command_char = 'a';
    } else {
      last_command_char = 'i';
    }
    if (setup_for_undo) {
      AppendToUndobuff(mkstr(last_command_char));
    }
    n = bot.index - top.index + 1;
    while (n--) {
      if (!delchar(TRUE, FALSE)) {
        break;
      }
    }
  } else {
    if (endofline(&top)) {
      if (nextline(&top)) {
        if (lineempty(nextline(&top))) {
          last_command_char = 'a';
        } else {
          last_command_char = 'i';
        }
      } else {
        last_command_char = 'a';
      }
    } else {
      last_command_char = 'i';
    }
    if (setup_for_undo) {
      AppendToUndobuff(mkstr(last_command_char));
    }

    n = Curschar->index;
    while (Curschar->index >= n) {
      if (!delchar(TRUE, FALSE)) {
        break;
      }
    }

    top = *Curschar;
    *Curschar = *nextline(Curschar);
    delline(nlines - 2);
    Curschar->index = 0;
    n = bot.index;
    if (!mincl) {
      n--;
    }

    while (n-- >= 0) {
      if (!delchar(TRUE, FALSE)) {
        break;
      }
    }
    *Curschar = top;
    (void)dojoin(FALSE, FALSE);
  }

  if (mtype == MCHAR && nlines == 1 && redraw && P(P_NU) == FALSE) {
    S_LINE_NOT_VALID;
  } else {
    S_NOT_VALID;
  }

  if (nlines > P(P_RP)) {
    smsg("%d fewer lines", nlines);
  }

  if (setup_for_undo) {
    AppendToUndobuff(Yankbuff);
    AppendToUndobuff(ESC_STR);
  }
}

static void dochange(void) {
  LPtr l;

  if (lt(Curschar, &startop)) {
    l = *Curschar;
  } else {
    l = startop;
  }

  dodelete(FALSE, FALSE, !UndoInProgress);

  if ((l.index > Curschar->index) && !lineempty(Curschar)) {
    inc(Curschar);
  }

  startinsert(FALSE);
}

static bool_t doyank(void) {
  LPtr top = startop;
  LPtr bot = *Curschar;
  char *ybend = &Yankbuff[YANKSIZE - 1];
  int nlines;

  Yankbuffptr = Yankbuff;

  if (lt(&bot, &top)) {
    pswap(top, bot);
  }

  nlines = cntllines(&top, &bot);

  ybtype = mtype;
  ybcrossline = (LINEOF(&top) != LINEOF(&bot));

  if (mtype == MLINE) {
    ybcrossline = TRUE;
    top.index = 0;
    bot.index = (int)strlen(bot.linep->s);
    if (dec(&bot) == -1) {
      *Yankbuff = NUL;
      Yankbuffptr = NULL;
      return TRUE;
    }
  } else {
    if (!mincl && !equal(&top, &bot)) {
      dec(&bot);
    }
  }

  for (; ltoreq(&top, &bot); inc(&top)) {
    *Yankbuffptr = (gchar(&top) != NUL) ? gchar(&top) : NL;
    Yankbuffptr++;
    if (Yankbuffptr >= ybend) {
      *Yankbuffptr = NUL;
      msg("yank too big for buffer");
      ybtype = MBAD;
      return FALSE;
    }
  }

  *Yankbuffptr = NUL;

  if (op_pending == YANK && nlines > P(P_RP)) {
    smsg("%d lines yanked", nlines);
  }

  return TRUE;
}

static void doput(int dir) {
  bool_t type;

  if (ybtype == MBAD) {
    beep();
    return;
  }
  type = (ybtype == MCHAR);
  if (dir == FORWARD) {
    stuffReadbuff(type ? "a" : "o");
  } else {
    stuffReadbuff(type ? "i" : "O");
  }

  stuffReadbuff(Yankbuff);
  stuffReadbuff(ESC_STR);

  if (ybtype != MCHAR) {
    stuffReadbuff("^");
  }
}

static void startinsert(int startln) {
  *Insstart = *Curschar;
  if (startln) {
    Insstart->index = 0;
  }
  *Insbuff = NUL;
  Insbuffptr = NULL;

  State = INSERT;
  if (P(P_MO)) {
    msg((last_command == 'R') ? "Replace Mode" : "Insert Mode");
  }
}

void ResetBuffers(void) {
  if (UndoInProgress) {
    return;
  }

  *Redobuff = NUL;
  Redobuffptr = NULL;

  *Undobuff = NUL;
  Undobuffptr = NULL;

  *UndoUndobuff = NUL;
  UndoUndobuffptr = NULL;
}

void AppendToInsbuff(const char *s) {
  if (UndoInProgress) {
    return;
  }

  if (Insbuffptr == NULL) {
    if ((strlen(s) + 1) < INSERT_SIZE) {
      strcpy(Insbuff, s);
      Insbuffptr = Insbuff;
      return;
    }
  } else if ((strlen(Insbuff) + strlen(s) + 1) < INSERT_SIZE) {
    strcat(Insbuff, s);
    return;
  }
  emsg("Couldn't AppendToInsbuff() - clearing Insbuff");
  *Insbuff = NUL;
  Insbuffptr = NULL;
}

#define BUF_CORRUPT_1 ((char *)(intptr_t)(-1))
#define BUF_CORRUPT_2 ((char *)(intptr_t)(-2))

void AppendToRedobuff(const char *s) {
  if (UndoInProgress) {
    return;
  }

  if (Redobuffptr == BUF_CORRUPT_2) {
    return;
  }
  if (Redobuffptr == BUF_CORRUPT_1) {
    Redobuffptr = BUF_CORRUPT_2;
    emsg("Couldn't AppendToRedobuff() - Redobuff corrupt");
    return;
  }
  if (Redobuffptr == NULL) {
    if ((strlen(s) + 1) < REDO_UNDO_SIZE) {
      strcpy(Redobuff, s);
      Redobuffptr = Redobuff;
      return;
    }
  } else if ((strlen(Redobuff) + strlen(s) + 1) < REDO_UNDO_SIZE) {
    strcat(Redobuff, s);
    return;
  }
  emsg("Couldn't AppendToRedobuff() - clearing Redobuff");
  *Redobuff = NUL;
  Redobuffptr = BUF_CORRUPT_1;
}

void AppendNumberToRedobuff(int n) {
  char buf[32];

  if (UndoInProgress) {
    return;
  }

  snprintf(buf, sizeof(buf), "%d", n);
  AppendToRedobuff(buf);
}

void AppendToUndobuff(const char *s) {
  if (UndoInProgress) {
    return;
  }

  if (Undobuffptr == BUF_CORRUPT_2) {
    return;
  }
  if (Undobuffptr == BUF_CORRUPT_1) {
    Undobuffptr = BUF_CORRUPT_2;
    emsg("Couldn't AppendToUndobuff() - Undobuff corrupt");
    return;
  }
  if (Undobuffptr == NULL) {
    if ((strlen(s) + 1) < REDO_UNDO_SIZE) {
      strcpy(Undobuff, s);
      Undobuffptr = Undobuff;
      return;
    }
  } else if ((strlen(Undobuff) + strlen(s) + 1) < REDO_UNDO_SIZE) {
    strcat(Undobuff, s);
    return;
  }
  emsg("Couldn't AppendToUndobuff() - clearing Undobuff");
  *Undobuff = NUL;
  Undobuffptr = BUF_CORRUPT_1;
}

void AppendNumberToUndobuff(int n) {
  char buf[32];

  if (UndoInProgress) {
    return;
  }

  snprintf(buf, sizeof(buf), "%d", n);
  AppendToUndobuff(buf);
}

void AppendPositionToUndobuff(int column, int row) {
  if (UndoInProgress) {
    return;
  }

  AppendNumberToUndobuff(row);
  AppendToUndobuff("G");
  AppendNumberToUndobuff(column);
  if (column) {
    AppendToUndobuff("l");
  }
}

void AppendToUndoUndobuff(const char *s) {
  if (UndoInProgress) {
    return;
  }

  if (UndoUndobuffptr == BUF_CORRUPT_2) {
    return;
  }
  if (UndoUndobuffptr == BUF_CORRUPT_1) {
    UndoUndobuffptr = BUF_CORRUPT_2;
    emsg("Couldn't AppendToUndoUndobuff() - UndoUndobuff corrupt");
    return;
  }
  if (UndoUndobuffptr == NULL) {
    if ((strlen(s) + 1) < REDO_UNDO_SIZE) {
      strcpy(UndoUndobuff, s);
      UndoUndobuffptr = UndoUndobuff;
      return;
    }
  } else if ((strlen(UndoUndobuff) + strlen(s) + 1) < REDO_UNDO_SIZE) {
    strcat(UndoUndobuff, s);
    return;
  }
  emsg("Couldn't AppendToUndoUndobuff() - clearing UndoUndobuff");
  *UndoUndobuff = NUL;
  UndoUndobuffptr = BUF_CORRUPT_1;
}

void AppendNumberToUndoUndobuff(int n) {
  char buf[32];

  if (UndoInProgress) {
    return;
  }

  snprintf(buf, sizeof(buf), "%d", n);
  AppendToUndoUndobuff(buf);
}

void AppendPositionToUndoUndobuff(int column, int row) {
  if (UndoInProgress) {
    return;
  }

  AppendNumberToUndoUndobuff(row);
  AppendToUndoUndobuff("G");
  AppendNumberToUndoUndobuff(column);
  if (column) {
    AppendToUndoUndobuff("l");
  }
}

static bool_t dojoin(bool_t leading_space, bool_t strip_leading_spaces) {
  int scol;
  int currsize;
  int nextsize;

  if (nextline(Curschar) == NULL) {
    return FALSE;
  }

  nextsize = (int)strlen(Curschar->linep->next->s);
  if (!canincrease(nextsize)) {
    return FALSE;
  }

  currsize = (int)strlen(Curschar->linep->s);

  while (oneright()) {
  }

  strcat(Curschar->linep->s, Curschar->linep->next->s);

  Curschar->linep = Curschar->linep->next;
  scol = Curschar->index;

  if (nextline(Curschar) != NULL) {
    delline(1);
    Curschar->linep = Curschar->linep->prev;
  } else {
    delline(1);
  }

  Curschar->index = scol;

  if (currsize) {
    oneright();
  }

  if (nextsize != 0 && strip_leading_spaces) {
    while (gchar(Curschar) == ' ' || gchar(Curschar) == TAB) {
      delchar(TRUE, TRUE);
    }
    if (leading_space) {
      inschar(' ');
    }
  }
  CHANGED;

  return TRUE;
}

bool_t linewhite(LPtr *p) {
  int i = 1;
  char c = p->linep->s[0];

  while (c != NUL) {
    if (c != ' ' && c != '\t') {
      return FALSE;
    }
    c = p->linep->s[i++];
  }
  return TRUE;
}
