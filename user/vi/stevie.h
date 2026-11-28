/*
 * STEVIE - Simply Try this Editor for VI Enthusiasts
 *
 * Code Contributions By : Tim Thompson           twitch!tjt
 *                         Tony Andrews           onecom!wldrdg!tony
 *                         G. R. (Fred) Walter    watmath!grwalter
 *                         David Allison          Archimedes & DaveOS ports
 */

#ifndef STEVIE_H
#define STEVIE_H

#include "env.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ascii.h"
#include "keymap.h"
#include "param.h"
#include "term.h"
#include "macros.h"

#define NORMAL 0
#define CMDLINE 1
#define INSERT 2
#define REPLACE 3
#define APPEND 4
#define UNDO 5
#define REDO 6
#define PUT 7
#define FORWARD 8
#define BACKWARD 9
#define VALID 10
#define NOT_VALID 11
#define VALID_TO_CURSCHAR 12
#define UPDATE_CURSOR 13
#define UPDATE_ALL 14

typedef int bool_t;

#ifndef TRUE
#define FALSE (0)
#define TRUE (1)
#endif
#define SORTOF (2)
#define YES TRUE
#define NO FALSE
#define MAYBE SORTOF

/* Maximum screen dimensions (wide enough for modern terminals). */
#define MAX_COLUMNS 512L

/* Buffer sizes */
#define CMDBUFFSIZE MAX_COLUMNS
#define LSIZE 512
#define IOSIZE (1024 + 1)
#define YANKSIZE 5200
#define INSERT_SIZE 5300
#define REDO_UNDO_SIZE 5400
#define READSIZE 5500

#define SLOP 10
#define LINEINC 10000

#define CHANGED Changed = TRUE
#define UNCHANGED Changed = FALSE

#define S_NOT_VALID NumLineSizes = -1
#define S_LINE_NOT_VALID LineNotValid = TRUE
#define S_CHECK_TOPCHAR_AND_BOTCHAR CheckTopcharAndBotchar = TRUE
#define S_MUST_UPDATE_BOTCHAR MustUpdateBotchar = TRUE
#define S_VALID_TO_CURSCHAR ValidToCurschar = TRUE

struct line {
  struct line *next; /* next line */
  struct line *prev; /* previous line */
  char *s;           /* text for this line */
  int size;          /* actual size of space at 's' */
  unsigned long num; /* line "number" */
};

#define LINEOF(x) ((x)->linep->num)

struct lptr {
  struct line *linep; /* line we're referencing */
  int index;          /* position within that line */
};

typedef struct line LINE;
typedef struct lptr LPtr;

struct charinfo {
  char ch_size;
  char *ch_str;
};

extern struct charinfo chars[];

extern int State;
extern int Rows;
extern int Columns;
extern int CheckTopcharAndBotchar;
extern int MustUpdateBotchar;
extern int ValidToCurschar;
extern int LineNotValid;
extern int NumLineSizes;
extern LINE **LinePointers;
extern char *LineSizes;
extern char *Filename;
extern LPtr *Filemem;
extern LPtr *Filetop;
extern LPtr *Fileend;
extern LPtr *Topchar;
extern LPtr *Botchar;
extern LPtr *Curschar;
extern LPtr *Insstart;
extern int Cursrow;
extern int Curscol;
extern int Cursvcol;
extern int Curswant;
extern bool_t set_want_col;
extern int Prenum;
extern bool_t Changed;
extern bool_t RedrawingDisabled;
extern bool_t UndoInProgress;
extern char *IObuff;
extern char *Insbuffptr;
extern char *Insbuff;
extern char *Readbuffptr;
extern char *Readbuff;
extern char *Redobuffptr;
extern char *Redobuff;
extern char *Undobuffptr;
extern char *Undobuff;
extern char *UndoUndobuffptr;
extern char *UndoUndobuff;
extern char *Yankbuffptr;
extern char *Yankbuff;
extern char last_command;
extern char last_command_char;

/* alloc.c */
char *alloc(unsigned size);
char *strsave(const char *string);
void screenalloc(void);
void filealloc(void);
void freeall(void);
LINE *newline(int nchars);
bool_t canincrease(int n);

/* cmdline.c */
void readcmdline(char firstc, char *cmdline);
void dotag(char *tag, bool_t force);
void msg(const char *s);
void emsg(const char *s);
void smsg(const char *s, ...);
void gotocmdline(bool_t clr, char firstc);
void wait_return(void);

/* dec.c */
int dec(LPtr *lp);

/* edit.c */
void edit(void);
void insertchar(char c);
void getout(int r);
void scrollup(int nlines);
void scrolldown(int nlines);
void beginline(bool_t flag);
bool_t oneright(void);
bool_t oneleft(void);
bool_t oneup(int n);
bool_t onedown(int n);

/* fileio.c */
void filemess(const char *s);
void renum(void);
bool_t readfile(const char *fname, LPtr *fromp, bool_t nochangename);
bool_t writeit(const char *fname, LPtr *start, LPtr *end);

/* s_io.c */
void s_cursor_off(void);
void s_cursor_on(void);
void s_clear(void);
void s_refresh(int type);
void Update_Botchar(void);

/* help.c */
bool_t help(void);

/* inc.c */
int inc(LPtr *lp);

/* linefunc.c */
LPtr *nextline(LPtr *curr);
LPtr *prevline(LPtr *curr);
void coladvance(LPtr *p, int want_col);

/* main.c */
void stuffReadbuff(const char *s);
void stuffnumReadbuff(int n);
char vgetc(void);
char vpeekc(void);

/* mark.c */
void setpcmark(void);
void clrall(void);
void clrmark(LINE *line);
bool_t setmark(char c);
LPtr *getmark(char c);

/* misccmds.c */
bool_t OpenForward(int can_ai);
bool_t OpenBackward(int can_ai);
void fileinfo(void);
void inschar(char c);
void insstr(const char *s);
void delline(int nlines);
bool_t delchar(bool_t fixpos, bool_t undo);
bool_t join_to_prevline(void);
bool_t join_to_nextline(void);
int cntllines(LPtr *pbegin, LPtr *pend);
int plines(const char *s);
LPtr *gotoline(int n);

/* normal.c */
void normal(char c);
void ResetBuffers(void);
void AppendToInsbuff(const char *s);
void AppendToRedobuff(const char *s);
void AppendNumberToRedobuff(int n);
void AppendToUndobuff(const char *s);
void AppendNumberToUndobuff(int n);
void AppendPositionToUndobuff(int column, int row);
void AppendToUndoUndobuff(const char *s);
void AppendNumberToUndoUndobuff(int n);
void AppendPositionToUndoUndobuff(int column, int row);
bool_t linewhite(LPtr *p);

/* mk.c */
char *mkstr(char c);
char *mkline(int n);

/* param.c */
void doset(char *arg, bool_t inter);

/* screen.c */
void cursupdate(int type);

/* search.c */
void doglob(LPtr *lp, LPtr *up, char *cmd);
void dosub(LPtr *lp, LPtr *up, char *cmd);
void searchagain(int dir);
bool_t dosearch(int dir, char *str);
bool_t repsearch(bool_t flag);
bool_t searchc(char c, int dir, int type);
bool_t crepsearch(int flag);
bool_t findfunc(int dir);
LPtr *showmatch(void);
LPtr *fwd_word(LPtr *p, int type);
LPtr *bck_word(LPtr *p, int type);
LPtr *end_word(LPtr *p, int type);

/* format_l.c */
char *format_line(const char *ptr, int *len);

#ifdef DAVEOS
#include "daveos.h"
#endif

#endif
