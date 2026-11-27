/*
 * STEVIE - allocation and buffer management routines.
 */

#include "stevie.h"

char *alloc(unsigned size) {
  char *p = (char *)malloc(size);
  if (p == NULL) {
    emsg("alloc() is unable to find memory!");
    sleep(2);
  }
  return p;
}

char *strsave(const char *string) {
  char *s = alloc((unsigned)(strlen(string) + 1));
  if (s != NULL) {
    strcpy(s, string);
  }
  return s;
}

void screenalloc(void) {
  int i;

  if (LinePointers != NULL) {
    free(LinePointers);
  }
  if (LineSizes != NULL) {
    free(LineSizes);
  }

  LinePointers = (LINE **)malloc((size_t)Rows * sizeof(LINE *));
  LineSizes = (char *)malloc((size_t)Rows);
  if (LinePointers == NULL || LineSizes == NULL) {
    fprintf(stderr, "Unable to allocate screen memory!\n");
    getout(1);
  }
  for (i = 0; i < Rows; i++) {
    LinePointers[i] = NULL;
    LineSizes[i] = 0;
  }
  NumLineSizes = -1;
}

LINE *newline(int nchars) {
  LINE *l;

  if (nchars <= 0) {
    nchars = 1;
  }

  l = (LINE *)alloc((unsigned)sizeof(LINE));
  if (l != NULL) {
    l->s = alloc((unsigned)nchars);
    if (l->s != NULL) {
      l->s[0] = NUL;
      l->size = nchars;
      l->prev = NULL;
      l->next = NULL;
      l->num = 0;
    } else {
      free(l);
      l = NULL;
    }
  }
  return l;
}

void filealloc(void) {
  Filemem->linep = newline(1);
  Filetop->linep = newline(1);
  Fileend->linep = newline(1);
  if (Filemem->linep == NULL || Filetop->linep == NULL ||
      Fileend->linep == NULL) {
    fprintf(stderr, "Unable to allocate file memory!\n");
    getout(1);
  }
  Filemem->index = 0;
  Filetop->index = 0;
  Fileend->index = 0;

  Filetop->linep->prev = NULL;
  Filetop->linep->next = Filemem->linep;
  Filemem->linep->prev = Filetop->linep;

  Filemem->linep->next = Fileend->linep;
  Fileend->linep->prev = Filemem->linep;
  Fileend->linep->next = NULL;

  *Curschar = *Filemem;
  *Topchar = *Filemem;

  Filemem->linep->num = 0;
  Fileend->linep->num = 0xffffffffUL;

  clrall();
}

void freeall(void) {
  LINE *lp;
  LINE *xlp;
  int i;

  for (lp = Filetop->linep; lp != NULL; lp = xlp) {
    if (lp->s != NULL) {
      free(lp->s);
    }
    xlp = lp->next;
    free(lp);
  }

  Curschar->linep = NULL;
  Filemem->linep = NULL;
  Filetop->linep = NULL;
  Fileend->linep = NULL;

  for (i = 0; i < Rows; i++) {
    LinePointers[i] = NULL;
    LineSizes[i] = 0;
  }
  NumLineSizes = -1;
}

bool_t canincrease(int n) {
  int nsize = (int)strlen(Curschar->linep->s) + 1 + n;
  char *s;

  if (nsize <= Curschar->linep->size) {
    return TRUE;
  }

  s = alloc((unsigned)(nsize + SLOP));
  if (s == NULL) {
    emsg("Can't add anything, file is too big!");
    State = NORMAL;
    return FALSE;
  }
  Curschar->linep->size = nsize + SLOP;
  strcpy(s, Curschar->linep->s);
  free(Curschar->linep->s);
  Curschar->linep->s = s;

  return TRUE;
}
