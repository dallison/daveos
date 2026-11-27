/*
 * STEVIE - Simply Try this Editor for VI Enthusiasts
 *
 * Terminal escape sequences (ANSI / VT100 for DaveOS serial & telnet).
 */

#ifndef STEVIE_TERM_H
#define STEVIE_TERM_H

#ifdef DAVEOS
#define T_ED "\033[2J\033[H" /* erase display and home cursor */
#define T_END_D "\033[J"     /* erase to end of display */
#define T_EL "\033[2K"       /* erase entire current line */
#define T_END_L "\033[K"     /* erase to end of current line */
#define T_IL "\033[L"        /* insert one line */
#define T_DL "\033[M"        /* delete one line */
#define T_CI ""              /* invisible cursor */
#define T_CV ""              /* visible cursor */
#define T_TP "\033[m"        /* plain text */
#define T_TI "\033[7m"       /* inverse-video text */
#endif

#endif
