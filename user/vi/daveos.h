/*
 * DaveOS machine-dependent routines for STEVIE.
 */

#ifndef STEVIE_DAVEOS_H
#define STEVIE_DAVEOS_H

#include <stdio.h>

void set_ostate(void);
void set_nstate(void);
void flushbuf(void);
int inchar(void);
void outchar(char c);
void outstr(const char *s);
void beep(void);
void windinit(void);
void check_winsize(void);
void windexit(int r);
void windgoto(int r, int c);
void delay(void);
FILE *fopenb(const char *fname, const char *mode);
int stevie_isascii(int c);

#endif
