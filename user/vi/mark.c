/*
 * STEVIE - marks management.
 */

#include "stevie.h"

#define NMARKS 10

struct mark {
  char name;
  LPtr pos;
};

static struct mark mlist[NMARKS];
static struct mark pcmark;
static bool_t pcvalid = FALSE;

bool_t setmark(char c) {
  int i;

  if (!isalpha((unsigned char)c)) {
    return FALSE;
  }

  for (i = 0; i < NMARKS; i++) {
    if (mlist[i].name == c) {
      mlist[i].pos = *Curschar;
      return TRUE;
    }
  }

  for (i = 0; i < NMARKS; i++) {
    if (mlist[i].name == NUL) {
      mlist[i].name = c;
      mlist[i].pos = *Curschar;
      return TRUE;
    }
  }
  return FALSE;
}

void setpcmark(void) {
  pcmark.pos = *Curschar;
  pcvalid = TRUE;
}

LPtr *getmark(char c) {
  int i;

  if (c == '\'' || c == '`') {
    return pcvalid ? &(pcmark.pos) : NULL;
  }

  for (i = 0; i < NMARKS; i++) {
    if (mlist[i].name == c) {
      return &(mlist[i].pos);
    }
  }
  return NULL;
}

void clrall(void) {
  int i;

  for (i = 0; i < NMARKS; i++) {
    mlist[i].name = NUL;
  }
  pcvalid = FALSE;
}

void clrmark(LINE *line) {
  int i;

  for (i = 0; i < NMARKS; i++) {
    if (mlist[i].pos.linep == line) {
      mlist[i].name = NUL;
    }
  }
  if (pcvalid && pcmark.pos.linep == line) {
    pcvalid = FALSE;
  }
}
