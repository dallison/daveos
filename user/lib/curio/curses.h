/* Curio: a curses implementation written for DaveOS.
 * The calls match the curses API. This is not ncurses and shares no
 * ncurses source. */
#ifndef CURIO_CURSES_H
#define CURIO_CURSES_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned int chtype;
typedef chtype attr_t;

#define A_CHARTEXT 0x000000ffu
#define A_COLOR 0x0000ff00u
#define A_STANDOUT 0x00010000u
#define A_UNDERLINE 0x00020000u
#define A_REVERSE 0x00040000u
#define A_BLINK 0x00080000u
#define A_DIM 0x00100000u
#define A_BOLD 0x00200000u
#define A_ALTCHARSET 0x00400000u
#define A_INVIS 0x00800000u
#define A_PROTECT 0x01000000u
#define A_ITALIC 0x02000000u
#define A_ATTRIBUTES (~A_CHARTEXT)
#define A_NORMAL 0u

#define WA_NORMAL A_NORMAL
#define WA_STANDOUT A_STANDOUT
#define WA_UNDERLINE A_UNDERLINE
#define WA_REVERSE A_REVERSE
#define WA_BLINK A_BLINK
#define WA_DIM A_DIM
#define WA_BOLD A_BOLD
#define WA_ALTCHARSET A_ALTCHARSET
#define WA_INVIS A_INVIS
#define WA_PROTECT A_PROTECT
#define WA_ITALIC A_ITALIC

#define COLOR_PAIR(n) ((chtype)(((unsigned)(n) & 0xffu) << 8))
#define PAIR_NUMBER(a) ((short)(((chtype)(a) & A_COLOR) >> 8))

#define COLOR_BLACK 0
#define COLOR_RED 1
#define COLOR_GREEN 2
#define COLOR_YELLOW 3
#define COLOR_BLUE 4
#define COLOR_MAGENTA 5
#define COLOR_CYAN 6
#define COLOR_WHITE 7

/* VT100 alternate-character indices. Paint sends the box-drawing set with
 * SO/SI so the console can draw lines, corners, and crosses. */
#define ACS_ULCORNER (A_ALTCHARSET | (chtype)'l')
#define ACS_LLCORNER (A_ALTCHARSET | (chtype)'m')
#define ACS_URCORNER (A_ALTCHARSET | (chtype)'k')
#define ACS_LRCORNER (A_ALTCHARSET | (chtype)'j')
#define ACS_LTEE (A_ALTCHARSET | (chtype)'t')
#define ACS_RTEE (A_ALTCHARSET | (chtype)'u')
#define ACS_TTEE (A_ALTCHARSET | (chtype)'w')
#define ACS_BTEE (A_ALTCHARSET | (chtype)'v')
#define ACS_HLINE (A_ALTCHARSET | (chtype)'q')
#define ACS_VLINE (A_ALTCHARSET | (chtype)'x')
#define ACS_PLUS (A_ALTCHARSET | (chtype)'n')
#define ACS_DIAMOND (A_ALTCHARSET | (chtype)'`')
#define ACS_CKBOARD (A_ALTCHARSET | (chtype)'a')
#define ACS_DEGREE (A_ALTCHARSET | (chtype)'f')
#define ACS_PLMINUS (A_ALTCHARSET | (chtype)'g')
#define ACS_BULLET (A_ALTCHARSET | (chtype)'~')
#define ACS_LARROW (A_ALTCHARSET | (chtype)',')
#define ACS_RARROW (A_ALTCHARSET | (chtype)'+')
#define ACS_DARROW (A_ALTCHARSET | (chtype)'.')
#define ACS_UARROW (A_ALTCHARSET | (chtype)'-')
#define ACS_BOARD (A_ALTCHARSET | (chtype)'h')
#define ACS_BLOCK (A_ALTCHARSET | (chtype)'0')

#define KEY_CODE_YES 0400
#define KEY_BREAK 0401
#define KEY_DOWN 0402
#define KEY_UP 0403
#define KEY_LEFT 0404
#define KEY_RIGHT 0405
#define KEY_HOME 0406
#define KEY_BACKSPACE 0407
#define KEY_F0 0410
#define KEY_F(n) (KEY_F0 + (n))
#define KEY_DL 0510
#define KEY_IL 0511
#define KEY_DC 0512
#define KEY_IC 0513
#define KEY_NPAGE 0522
#define KEY_PPAGE 0523
#define KEY_ENTER 0527
#define KEY_END 0550
#define KEY_BTAB 0541
#define KEY_RESIZE 0632

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#define OK 0
#define ERR (-1)

typedef struct _win_st {
  short _cury, _curx;
  short _maxy, _maxx;
  short _begy, _begx;
  short _pary, _parx;
  attr_t _attrs;
  chtype _bkgd;
  int _delay;
  unsigned char _scroll;
  unsigned char _leaveok;
  unsigned char _keypad;
  unsigned char _clear;
  unsigned char _immed;
  unsigned char _sync;
  unsigned char _owns;
  unsigned char _sub;
  struct _win_st* _parent;
  chtype* _cells;
  int _stride;
  unsigned char* _dirty;
} WINDOW;

typedef struct screen SCREEN;

extern WINDOW* stdscr;
extern WINDOW* curscr;
extern WINDOW* newscr;
extern int LINES;
extern int COLS;
extern int COLORS;
extern int COLOR_PAIRS;
extern int TABSIZE;
extern int ESCDELAY;

#define getcury(win) ((win)->_cury)
#define getcurx(win) ((win)->_curx)
#define getmaxy(win) ((win)->_maxy)
#define getmaxx(win) ((win)->_maxx)
#define getbegy(win) ((win)->_begy)
#define getbegx(win) ((win)->_begx)
#define getyx(win, y, x) ((y) = (win)->_cury, (x) = (win)->_curx)
#define getmaxyx(win, y, x) ((y) = (win)->_maxy, (x) = (win)->_maxx)
#define getbegyx(win, y, x) ((y) = (win)->_begy, (x) = (win)->_begx)
#define getparyx(win, y, x) ((y) = (win)->_pary, (x) = (win)->_parx)

WINDOW* initscr(void);
int endwin(void);
int isendwin(void);
SCREEN* newterm(const char* type, FILE* outfd, FILE* infd);
SCREEN* set_term(SCREEN* screen);
void delscreen(SCREEN* screen);

int refresh(void);
int wrefresh(WINDOW* win);
int wnoutrefresh(WINDOW* win);
int doupdate(void);
int redrawwin(WINDOW* win);

int move(int y, int x);
int wmove(WINDOW* win, int y, int x);
int addch(chtype ch);
int waddch(WINDOW* win, chtype ch);
int mvaddch(int y, int x, chtype ch);
int mvwaddch(WINDOW* win, int y, int x, chtype ch);
int addstr(const char* s);
int addnstr(const char* s, int n);
int waddstr(WINDOW* win, const char* s);
int waddnstr(WINDOW* win, const char* s, int n);
int mvaddstr(int y, int x, const char* s);
int mvwaddstr(WINDOW* win, int y, int x, const char* s);
int mvwaddnstr(WINDOW* win, int y, int x, const char* s, int n);
int printw(const char* fmt, ...);
int wprintw(WINDOW* win, const char* fmt, ...);
int mvprintw(int y, int x, const char* fmt, ...);
int mvwprintw(WINDOW* win, int y, int x, const char* fmt, ...);

int erase(void);
int werase(WINDOW* win);
int clear(void);
int wclear(WINDOW* win);
int clrtoeol(void);
int wclrtoeol(WINDOW* win);
int clrtobot(void);
int wclrtobot(WINDOW* win);

int attron(attr_t attrs);
int attroff(attr_t attrs);
int attrset(attr_t attrs);
int wattron(WINDOW* win, attr_t attrs);
int wattroff(WINDOW* win, attr_t attrs);
int wattrset(WINDOW* win, attr_t attrs);
int standout(void);
int standend(void);
int wstandout(WINDOW* win);
int wstandend(WINDOW* win);
int color_set(short pair, void* opts);
int wcolor_set(WINDOW* win, short pair, void* opts);

int start_color(void);
int init_pair(short pair, short fg, short bg);
int pair_content(short pair, short* fg, short* bg);
int has_colors(void);
int can_change_color(void);
int use_default_colors(void);
int assume_default_colors(int fg, int bg);

int box(WINDOW* win, chtype verch, chtype horch);
int wborder(WINDOW* win, chtype ls, chtype rs, chtype ts, chtype bs, chtype tl,
            chtype tr, chtype bl, chtype br);
int hline(chtype ch, int n);
int whline(WINDOW* win, chtype ch, int n);
int vline(chtype ch, int n);
int wvline(WINDOW* win, chtype ch, int n);
int mvhline(int y, int x, chtype ch, int n);
int mvwhline(WINDOW* win, int y, int x, chtype ch, int n);
int mvvline(int y, int x, chtype ch, int n);
int mvwvline(WINDOW* win, int y, int x, chtype ch, int n);

WINDOW* newwin(int nlines, int ncols, int begy, int begx);
WINDOW* subwin(WINDOW* orig, int nlines, int ncols, int begy, int begx);
WINDOW* derwin(WINDOW* orig, int nlines, int ncols, int y, int x);
int delwin(WINDOW* win);
int mvwin(WINDOW* win, int y, int x);

int scrollok(WINDOW* win, int bf);
int scroll(WINDOW* win);
int scrl(int n);
int wscrl(WINDOW* win, int n);
int leaveok(WINDOW* win, int bf);
int clearok(WINDOW* win, int bf);
int idlok(WINDOW* win, int bf);
int idcok(WINDOW* win, int bf);
int immedok(WINDOW* win, int bf);
int syncok(WINDOW* win, int bf);
int keypad(WINDOW* win, int bf);
int nodelay(WINDOW* win, int bf);
int notimeout(WINDOW* win, int bf);
void timeout(int delay);
void wtimeout(WINDOW* win, int delay);
int meta(WINDOW* win, int bf);
int intrflush(WINDOW* win, int bf);

int cbreak(void);
int nocbreak(void);
int raw(void);
int noraw(void);
int echo(void);
int noecho(void);
int nl(void);
int nonl(void);
int curs_set(int visibility);
int beep(void);
int flash(void);

int getch(void);
int wgetch(WINDOW* win);
int mvgetch(int y, int x);
int mvwgetch(WINDOW* win, int y, int x);
int ungetch(int ch);
int flushinp(void);

chtype inch(void);
chtype winch(WINDOW* win);
chtype mvinch(int y, int x);
chtype mvwinch(WINDOW* win, int y, int x);
int insch(chtype ch);
int winsch(WINDOW* win, chtype ch);
int delch(void);
int wdelch(WINDOW* win);
int insertln(void);
int winsertln(WINDOW* win);
int deleteln(void);
int wdeleteln(WINDOW* win);
int insdelln(int n);
int winsdelln(WINDOW* win, int n);

int winnstr(WINDOW* win, char* s, int n);
int winstr(WINDOW* win, char* s);
int innstr(char* s, int n);
int instr(char* s);

int touchwin(WINDOW* win);
int wtouchln(WINDOW* win, int start, int count, int changed);
int overlay(const WINDOW* src, WINDOW* dst);
int overwrite(const WINDOW* src, WINDOW* dst);

int def_prog_mode(void);
int reset_prog_mode(void);
int savetty(void);
int resetty(void);
int baudrate(void);
char erasechar(void);
char killchar(void);
int has_ic(void);
int has_il(void);
const char* longname(void);
const char* termname(void);
const char* keyname(int key);
int has_key(int key);
int napms(int ms);
int delay_output(int ms);
int resizeterm(int lines, int cols);
int is_term_resized(int lines, int cols);
int wresize(WINDOW* win, int lines, int cols);

#ifdef __cplusplus
}
#endif

#endif
