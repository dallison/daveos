/*
 * STEVIE - Simply Try this Editor for VI Enthusiasts
 *
 * Code Contributions By : Tim Thompson           twitch!tjt
 *                         Tony Andrews           onecom!wldrdg!tony
 *                         G. R. (Fred) Walter    watmath!grwalter
 *                         David Allison          Archimedes & DaveOS ports
 */

#include "stevie.h"

int Rows;    /* Number of Rows and Columns */
int Columns; /* in the current window. */

int CheckTopcharAndBotchar = FALSE;
int MustUpdateBotchar = FALSE;
int ValidToCurschar = FALSE;
int LineNotValid = FALSE;

int NumLineSizes = -1;       /* # of active LineSizes */
LINE **LinePointers = NULL;  /* Pointer to the line for LineSizes */
char *LineSizes = NULL;      /* Size of a line (pline output) */

char *Filename = NULL; /* Current file name */

LPtr *Filemem;  /* First line of the file */
LPtr *Filetop;  /* Line 'above' the start of the file */
LPtr *Fileend;  /* Line 'below' the end of the file */
LPtr *Topchar;  /* Upper-left character on screen */
LPtr *Botchar;  /* First line just off bottom of screen */
LPtr *Curschar; /* Current cursor position in buffer */

int Curscol;  /* Current screen column */
int Cursrow;  /* Current screen row */
int Cursvcol; /* Current virtual column */
int Curswant = 0;

bool_t set_want_col;

int State = NORMAL;
int Prenum = 0;

LPtr *Insstart;
bool_t Changed = FALSE;

char *IObuff;

char *Insbuffptr = NULL;
char *Insbuff;

char *Readbuffptr = NULL;
char *Readbuff;

char *Redobuffptr = NULL;
char *Redobuff;

bool_t UndoInProgress = FALSE;
char *Undobuffptr = NULL;
char *Undobuff;

char *UndoUndobuffptr = NULL;
char *UndoUndobuff;

char *Yankbuffptr = NULL;
char *Yankbuff;

char last_command = NUL;
char last_command_char = NUL;

bool_t RedrawingDisabled = FALSE;

char **files = NULL;
int numfiles = 0;
int curfile;

static void usage(void) {
  fprintf(stderr, "usage: vi [file ...]\n");
  fprintf(stderr, "       vi -t tag\n");
  fprintf(stderr, "       vi +[num] file\n");
  fprintf(stderr, "       vi +/pat  file\n");
  fprintf(stderr, "\n  DaveOS port (from Archimedes STEVIE) by David Allison\n");
  exit(1);
}

int main(int argc, char **argv) {
  char *initstr;
  char *tag = NULL;
  char *pat = NULL;
  int line = -1;

  if (argc > 1) {
    switch (argv[1][0]) {
      case '-': /* -t tag */
        if (argv[1][1] != 't' || argc < 3 || argv[2] == NULL) {
          usage();
        }
        tag = argv[2];
        numfiles = 1;
        break;

      case '+': /* +n or +/pat */
        if (argv[1][1] == '/') {
          if (argc < 3 || argv[2] == NULL) {
            usage();
          }
          Filename = strsave(argv[2]);
          pat = &(argv[1][1]);
          numfiles = 1;
        } else if (isdigit((unsigned char)argv[1][1]) || argv[1][1] == NUL) {
          if (argc < 3 || argv[2] == NULL) {
            usage();
          }
          Filename = strsave(argv[2]);
          numfiles = 1;
          line = isdigit((unsigned char)argv[1][1]) ? atoi(&(argv[1][1])) : 0;
        } else {
          usage();
        }
        break;

      default:
        Filename = strsave(argv[1]);
        files = &(argv[1]);
        numfiles = argc - 1;
        break;
    }
  } else {
    numfiles = 1;
  }
  curfile = 0;

  windinit();

  Filetop = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Filemem = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Fileend = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Topchar = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Curschar = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Botchar = (LPtr *)alloc((unsigned)sizeof(LPtr));
  Insstart = (LPtr *)alloc((unsigned)sizeof(LPtr));
  IObuff = alloc(IOSIZE);
  Insbuff = alloc(INSERT_SIZE);
  Readbuff = alloc(READSIZE);
  Redobuff = alloc(REDO_UNDO_SIZE);
  Undobuff = alloc(REDO_UNDO_SIZE);
  UndoUndobuff = alloc(REDO_UNDO_SIZE);
  Yankbuff = alloc(YANKSIZE);
  if (Filetop == NULL || Filemem == NULL || Fileend == NULL ||
      Topchar == NULL || Curschar == NULL || Botchar == NULL ||
      Insstart == NULL || IObuff == NULL || Insbuff == NULL ||
      Readbuff == NULL || Redobuff == NULL || Undobuff == NULL ||
      UndoUndobuff == NULL || Yankbuff == NULL) {
    fprintf(stderr, "Can't allocate data structures\n");
    windexit(0);
  }
  screenalloc();
  filealloc();

  s_clear();

  initstr = getenv("EXINIT");
  if (initstr != NULL) {
    char *lp = getenv("LINES");
    char buf[128];
    if (lp != NULL) {
      snprintf(buf, sizeof(buf), "%s lines=%s", initstr, lp);
      readcmdline(':', buf);
    } else {
      readcmdline(':', initstr);
    }
  }

  if (Filename != NULL) {
    if (readfile(Filename, Filemem, FALSE)) {
      filemess("[New File]");
    }
  } else {
    s_refresh(NOT_VALID);
    msg("Empty Buffer");
  }

  setpcmark();

  if (tag) {
    stuffReadbuff(":ta ");
    stuffReadbuff(tag);
    stuffReadbuff("\n");
  } else if (pat) {
    stuffReadbuff(pat);
    stuffReadbuff("\n");
  } else if (line >= 0) {
    if (line > 0) {
      stuffnumReadbuff(line);
    }
    stuffReadbuff("G");
  }

  edit();
  return 0;
}

void stuffReadbuff(const char *s) {
  if (Readbuffptr == NULL) {
    if ((strlen(s) + 1) < READSIZE) {
      strcpy(Readbuff, s);
      Readbuffptr = Readbuff;
      return;
    }
  } else if ((strlen(Readbuff) + (strlen(s) + 1)) < READSIZE) {
    strcat(Readbuff, s);
    return;
  }
  emsg("Couldn't stuffReadbuff() - clearing Readbuff");
  *Readbuff = NUL;
  Readbuffptr = NULL;
}

void stuffnumReadbuff(int n) {
  char buf[32];
  snprintf(buf, sizeof(buf), "%d", n);
  stuffReadbuff(buf);
}

char vgetc(void) {
  int c;
  do {
    if (Readbuffptr != NULL) {
      char nextc = *Readbuffptr++;
      if (*Readbuffptr == NUL) {
        *Readbuff = NUL;
        Readbuffptr = NULL;
      }
      return nextc;
    }
    check_winsize();
    c = inchar();
  } while (c == -1);

  return (char)c;
}

char vpeekc(void) {
  if (Readbuffptr != NULL) {
    return *Readbuffptr;
  }
  return NUL;
}
