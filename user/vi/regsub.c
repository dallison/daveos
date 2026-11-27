/*
 * Modified Henry Spencer regsub for STEVIE.
 *
 * Copyright (c) 1986 by University of Toronto.
 * Written by Henry Spencer. Not derived from licensed software.
 */

#include "env.h"

#include <stdio.h>
#include <string.h>

#include "regexp.h"
#include "regmagic.h"

#define UCHARAT(p) ((int)*(unsigned char *)(p))

void regsub(regexp *prog, char *source, char *dest) {
  char *src;
  char *dst;
  char c;
  int no;
  size_t len;

  if (prog == NULL || source == NULL || dest == NULL) {
    regerror("NULL parm to regsub");
    return;
  }
  if (UCHARAT(prog->program) != MAGIC) {
    regerror("damaged regexp fed to regsub");
    return;
  }
  src = source;
  dst = dest;
  while ((c = *src++) != '\0') {
    if (c == '&') {
      no = 0;
    } else if (c == '\\' && '0' <= *src && *src <= '9') {
      no = *src++ - '0';
    } else {
      no = -1;
    }
    if (no < 0) {
      if (c == '\\' && (*src == '\\' || *src == '&')) {
        c = *src++;
      }
      *dst++ = c;
    } else if (prog->startp[no] != NULL && prog->endp[no] != NULL) {
      len = (size_t)(prog->endp[no] - prog->startp[no]);
      (void)strncpy(dst, prog->startp[no], len);
      dst += len;
      if (len != 0 && *(dst - 1) == '\0') {
        regerror("damaged match string");
        return;
      }
    }
  }
  *dst = '\0';
}
