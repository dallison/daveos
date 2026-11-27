/*
 * Modified Henry Spencer regular expression definitions for STEVIE.
 */

#ifndef STEVIE_REGEXP_H
#define STEVIE_REGEXP_H

#define NSUBEXP 10
typedef struct regexp {
  char *startp[NSUBEXP];
  char *endp[NSUBEXP];
  char regstart;   /* Internal use only. */
  char reganch;    /* Internal use only. */
  char *regmust;   /* Internal use only. */
  int regmlen;     /* Internal use only. */
  char program[1]; /* Unwarranted chumminess with compiler. */
} regexp;

regexp *regcomp(char *exp);
int regexec(regexp *prog, char *string, int at_bol);
void regsub(regexp *prog, char *source, char *dest);
void regerror(char *s);

#ifndef ORIGINAL
extern int reg_ic; /* set non-zero to ignore case in searches */
#endif

#endif
