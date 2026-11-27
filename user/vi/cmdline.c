/*
 * STEVIE - colon commands, search prompts, tags, and status messages.
 */

#include "stevie.h"

static char *altfile = NULL;
static int altline;

static const char *nowrtmsg = "No write since last change (use ! to override)";

extern char **files;
extern int curfile;
extern int numfiles;

static LPtr l_pos, u_pos;
static bool_t interactive;

static bool_t doecmd(char *arg);
static void badcmd(void);
static void doshell(void);
static void get_range(char **cp);
static LPtr *get_line(char **cp);

void readcmdline(char firstc, char *cmdline) {
  char c;
  char buff[CMDBUFFSIZE];
  char cmdbuf[CMDBUFFSIZE];
  char argbuf[CMDBUFFSIZE];
  char *p, *q, *cmd, *arg;
  bool_t literal_next_flag = FALSE;

  l_pos.linep = NULL;
  u_pos.linep = NULL;

  interactive = (cmdline == NULL);

  if (interactive) {
    gotocmdline(YES, firstc);
  }
  p = buff;
  if (firstc != ':') {
    *p++ = firstc;
  }

  if (interactive) {
    for (;;) {
      c = vgetc();
      if (c == CTRL('V') && !literal_next_flag) {
        literal_next_flag = TRUE;
        outchar('^');
        continue;
      }
      if (c == '\n' || ((c == '\r' || c == ESC) && !literal_next_flag)) {
        break;
      }
      if ((c == '\b' || (unsigned char)c == 127) && !literal_next_flag) {
        if (p > buff + (firstc != ':')) {
          p--;
          gotocmdline(YES, firstc == ':' ? ':' : NUL);
          for (q = buff; q < p; q++) {
            outstr(chars[(unsigned char)*q].ch_str);
          }
        } else {
          msg("");
          return;
        }
        continue;
      }
      if ((c == '@') && !literal_next_flag) {
        p = buff;
        if (firstc != ':') {
          *p++ = firstc;
        }
        gotocmdline(YES, firstc);
        continue;
      }
      if (literal_next_flag) {
        literal_next_flag = FALSE;
        outchar('\b');
      }
      if ((unsigned char)c >= 0x80) {
        beep();
        continue;
      }
      if (p < buff + CMDBUFFSIZE - 1) {
        outstr(chars[(unsigned char)c].ch_str);
        *p++ = c;
      } else {
        beep();
      }
    }
    *p = '\0';
  } else {
    if (strlen(cmdline) > CMDBUFFSIZE - 2) {
      return;
    }
    strcpy(p, cmdline);
  }

  for (cmd = buff; *cmd != NUL && isspace((unsigned char)*cmd); cmd++) {
  }

  c = *cmd;
  if (c == '/' || c == '?') {
    cmd++;
    if ((*cmd == c) || (*cmd == NUL)) {
      searchagain((c == '/') ? FORWARD : BACKWARD);
      return;
    }
    p = strchr(cmd, NUL);
    if (p > cmd && *(p - 1) == c && (p - 1 == cmd || *(p - 2) != '\\')) {
      *(p - 1) = NUL;
    }
    dosearch((c == '/') ? FORWARD : BACKWARD, cmd);
    return;
  }

  get_range(&cmd);
  if (l_pos.linep != NULL) {
    if (LINEOF(&l_pos) > LINEOF(&u_pos)) {
      emsg("Invalid range");
      return;
    }
  }
  strcpy(cmdbuf, cmd);

  for (p = cmd; *p != NUL && !isspace((unsigned char)*p); p++) {
  }
  if (*p == NUL) {
    arg = NULL;
  } else {
    *p = NUL;
    for (p++; *p != NUL && isspace((unsigned char)*p); p++) {
    }
    if (*p == NUL) {
      arg = NULL;
    } else {
      strcpy(argbuf, p);
      arg = argbuf;
    }
  }

  if (strcmp(cmd, "q!") == 0) {
    getout(0);
  }
  if (strcmp(cmd, "q") == 0) {
    if (Changed) {
      emsg(nowrtmsg);
    } else {
      getout(0);
    }
    return;
  }
  if (strcmp(cmd, "w") == 0 || strcmp(cmd, "w!") == 0) {
    if (arg == NULL) {
      if (Filename != NULL) {
        if (!writeit(Filename, &l_pos, &u_pos)) {
          emsg("Problems occurred while writing output file");
        }
      } else {
        emsg("No output file");
      }
    } else {
      if (Filename == NULL) {
        Filename = strsave(arg);
      }
      (void)writeit(arg, &l_pos, &u_pos);
    }
    return;
  }
  if (strcmp(cmd, "wq") == 0 || strcmp(cmd, "wq!") == 0) {
    const char *target = (arg != NULL) ? arg : Filename;
    if (target != NULL) {
      if (writeit(target, NULL, NULL)) {
        getout(0);
      }
    } else {
      emsg("No output file");
    }
    return;
  }
  if (strcmp(cmd, "x") == 0) {
    if (Changed) {
      if (Filename != NULL) {
        if (!writeit(Filename, NULL, NULL)) {
          emsg("Problems occurred while writing output file");
          return;
        }
      } else {
        emsg("No output file");
        return;
      }
    }
    getout(0);
  }
  if (strcmp(cmd, "f") == 0 && arg == NULL) {
    fileinfo();
    return;
  }
  if (*cmd == 'n') {
    if ((curfile + 1) < numfiles) {
      stuffReadbuff(":e");
      if (cmd[1] == '!') {
        stuffReadbuff("!");
      }
      stuffReadbuff(" ");
      stuffReadbuff(files[++curfile]);
      stuffReadbuff("\n");
    } else {
      emsg("No more files!");
    }
    return;
  }
  if (*cmd == 'p') {
    if (curfile > 0) {
      stuffReadbuff(":e");
      if (cmd[1] == '!') {
        stuffReadbuff("!");
      }
      stuffReadbuff(" ");
      stuffReadbuff(files[--curfile]);
      stuffReadbuff("\n");
    } else {
      emsg("No more files!");
    }
    return;
  }
  if (strncmp(cmd, "rew", 3) == 0) {
    if (numfiles <= 1) {
      return;
    }
    curfile = 0;
    stuffReadbuff(":e");
    if (cmd[3] == '!') {
      stuffReadbuff("!");
    }
    stuffReadbuff(" ");
    stuffReadbuff(files[0]);
    stuffReadbuff("\n");
    return;
  }
  if (strcmp(cmd, "e") == 0) {
    if (Changed) {
      emsg(nowrtmsg);
    } else {
      if (arg != NULL && strcmp(arg, "%") == 0) {
        (void)doecmd(NULL);
        return;
      }
      (void)doecmd(arg);
    }
    return;
  }
  if (strcmp(cmd, "e!") == 0) {
    if (arg != NULL && strcmp(arg, "%") == 0) {
      if (!doecmd(NULL)) {
        ResetBuffers();
      }
      return;
    }
    if (!doecmd(arg)) {
      ResetBuffers();
    }
    return;
  }
  if (strcmp(cmd, "f") == 0) {
    Filename = strsave(arg);
    filemess("");
    return;
  }
  if (strcmp(cmd, "r") == 0 || strcmp(cmd, ".r") == 0) {
    if (arg == NULL) {
      badcmd();
      return;
    }
    if (readfile(arg, Curschar, TRUE)) {
      emsg("Can't open file");
      return;
    }
    ResetBuffers();
    CHANGED;
    return;
  }
  if (strcmp(cmd, ".=") == 0) {
    smsg("line %d", cntllines(Filemem, Curschar));
    return;
  }
  if (strcmp(cmd, "$=") == 0) {
    smsg("%d", cntllines(Filemem, Fileend) - 1);
    return;
  }
  if (strncmp(cmd, "ta", 2) == 0) {
    dotag(arg, cmd[2] == '!');
    return;
  }
  if (strcmp(cmd, "set") == 0) {
    doset(arg, interactive);
    return;
  }
  if (strcmp(cmd, "help") == 0) {
    if (help()) {
      s_clear();
    }
    return;
  }
  if (strcmp(cmd, "version") == 0) {
    extern char *Version;
    msg(Version);
    return;
  }
  if (strcmp(cmd, "sh") == 0) {
    doshell();
    return;
  }
  if (strncmp(cmd, "d", 1) == 0) {
    LINE *cp;
    int n;

    if (l_pos.linep == NULL) {
      l_pos = *Curschar;
    }
    if (u_pos.linep == NULL) {
      u_pos = l_pos;
    }

    ResetBuffers();
    n = RowNumber(&l_pos);
    AppendPositionToUndoUndobuff(0, n);
    AppendPositionToUndobuff(0, n);
    if ((Filetop->linep->next == l_pos.linep) &&
        (u_pos.linep->next == Fileend->linep)) {
      AppendToUndobuff("a");
    } else if (u_pos.linep->next == Fileend->linep) {
      AppendToUndobuff("o");
    } else {
      AppendToUndobuff("O");
    }

    n = 0;
    cp = l_pos.linep;
    for (; cp != NULL && cp != Fileend->linep; cp = cp->next) {
      AppendToUndobuff(cp->s);
      n++;
      if (cp == u_pos.linep) {
        break;
      }
      AppendToUndobuff(NL_STR);
    }
    AppendToUndobuff(ESC_STR);

    if (n > 1) {
      AppendNumberToUndoUndobuff(n);
    }
    AppendToUndoUndobuff("dd");

    *Curschar = l_pos;
    delline(n);
    S_NOT_VALID;
    return;
  }
  if (strncmp(cmd, "s/", 2) == 0) {
    dosub(&l_pos, &u_pos, cmdbuf + 1);
    return;
  }
  if (strncmp(cmd, "g/", 2) == 0) {
    doglob(&l_pos, &u_pos, cmdbuf + 1);
    return;
  }
  if (cmdbuf[0] == '!') {
    char *shcmd = &cmdbuf[1];
    while (*shcmd != '\0' && isspace((unsigned char)*shcmd)) {
      shcmd++;
    }
    if (*shcmd == '\0') {
      emsg("Incomplete shell escape command");
      return;
    }
    outstr("\r\n");
    set_ostate();
    (void)system(shcmd);
    set_nstate();
    wait_return();
    return;
  }
  if (*cmd == NUL && l_pos.linep != NULL) {
    if (u_pos.linep != NULL) {
      *Curschar = u_pos;
    } else {
      *Curschar = l_pos;
    }
    S_CHECK_TOPCHAR_AND_BOTCHAR;
    return;
  }
  badcmd();
}

static void get_range(char **cp) {
  LPtr *l;
  char *p;

  if (**cp == '%') {
    l_pos.index = 0;
    l_pos.linep = Filetop->linep->next;
    u_pos.index = 0;
    u_pos.linep = Fileend->linep->prev;
    (*cp)++;
    return;
  }
  if ((l = get_line(cp)) == NULL) {
    return;
  }

  l_pos = *l;

  for (p = *cp; *p != NUL && isspace((unsigned char)*p); p++) {
  }
  *cp = p;

  if (*p != ',') {
    u_pos = l_pos;
    return;
  }
  *cp = ++p;

  if ((l = get_line(cp)) == NULL) {
    u_pos = l_pos;
    return;
  }
  u_pos = *l;
}

static LPtr *get_line(char **cp) {
  static LPtr pos;
  LPtr *lp;
  char *p, c;
  int lnum;

  pos.index = 0;
  p = *cp;

  switch (c = *p++) {
    case '$':
      pos.linep = Fileend->linep->prev;
      break;

    case '.':
      pos.linep = Curschar->linep;
      break;

    case '\'':
      if ((lp = getmark(*p++)) == NULL) {
        emsg("Unknown mark");
        return NULL;
      }
      pos = *lp;
      break;

    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      for (lnum = c - '0'; isdigit((unsigned char)*p); p++) {
        lnum = (lnum * 10) + (*p - '0');
      }
      if (lnum == 0) {
        lnum = 1;
      }
      pos = *gotoline(lnum);
      break;

    default:
      return NULL;
  }

  while (*p != NUL && isspace((unsigned char)*p)) {
    p++;
  }

  if (*p == '-' || *p == '+') {
    bool_t neg = (*p++ == '-');
    for (lnum = 0; isdigit((unsigned char)*p); p++) {
      lnum = (lnum * 10) + (*p - '0');
    }
    if (neg) {
      lnum = -lnum;
    }
    pos = *gotoline(cntllines(Filemem, &pos) + lnum);
  }
  *cp = p;
  return &pos;
}

static void badcmd(void) {
  if (interactive) {
    emsg("Unrecognized command");
  }
}

void dotag(char *tag, bool_t force) {
  FILE *tp;
  char lbuf[LSIZE];
  char *fname, *str;

  if (tag == NULL || *tag == NUL) {
    emsg("No tag specified");
    return;
  }

  if ((tp = fopen("tags", "r")) == NULL) {
    emsg("Can't open tags file");
    return;
  }
  while (fgets(lbuf, LSIZE, tp) != NULL) {
    if ((fname = strchr(lbuf, TAB)) == NULL) {
      emsg("Format error in tags file");
      fclose(tp);
      return;
    }
    *fname++ = '\0';
    if ((str = strchr(fname, TAB)) == NULL) {
      emsg("Format error in tags file");
      fclose(tp);
      return;
    }
    *str++ = '\0';

    if (strcmp(lbuf, tag) == 0) {
      if (!force && Changed) {
        emsg(nowrtmsg);
        fclose(tp);
        return;
      }
      if (doecmd(fname)) {
        stuffReadbuff(str);
        stuffReadbuff("\007");
        fclose(tp);
        return;
      }
    }
  }
  emsg("tag not found");
  fclose(tp);
}

static bool_t doecmd(char *arg) {
  int line = 1;

  if (arg != NULL) {
    if (Filename != NULL) {
      if (strcmp(arg, Filename) == 0) {
        if (!Changed) {
          altfile = Filename;
          altline = cntllines(Filemem, Curschar);
          return TRUE;
        }
      }
    }
    if (strcmp(arg, "#") == 0) {
      char *s = Filename;

      if (altfile == NULL) {
        emsg("No alternate file");
        return FALSE;
      }
      if (Filename != NULL && strcmp(altfile, Filename) == 0) {
        if (!Changed) {
          line = altline;
          altline = cntllines(Filemem, Curschar);
          goto do_stuff_line;
        }
      }
      Filename = altfile;
      altfile = s;
      line = altline;
      altline = cntllines(Filemem, Curschar);
    } else {
      altfile = Filename;
      altline = cntllines(Filemem, Curschar);
      Filename = strsave(arg);
    }
  }
  if (Filename == NULL) {
    emsg("No filename");
    return FALSE;
  }

  freeall();
  filealloc();
  UNCHANGED;

  if (readfile(Filename, Filemem, FALSE)) {
    emsg("Can't open file");
    return FALSE;
  }
  *Topchar = *Curschar;
  if (line != 1) {
  do_stuff_line:
    stuffnumReadbuff(line);
    stuffReadbuff("G");
  }
  setpcmark();

  return TRUE;
}

static void doshell(void) {
  const char *sh = getenv("SHELL");
  if (sh == NULL || *sh == NUL) {
    sh = "/bin/sh";
  }
  gotocmdline(YES, NUL);
  outstr("\r\n");
  set_ostate();
  if (system(sh) < 0) {
    set_nstate();
    emsg("Exec failed");
    return;
  }
  set_nstate();
  wait_return();
}

void gotocmdline(bool_t clr, char firstc) {
  windgoto(Rows - 1, 0);
  if (clr) {
    outstr(T_EL);
  }
  if (firstc) {
    outchar(firstc);
  }
}

void msg(const char *s) {
  gotocmdline(YES, NUL);
  outstr(s);
  flushbuf();
}

void smsg(const char *s, ...) {
  char sbuf[MAX_COLUMNS + 1];
  va_list ap;

  va_start(ap, s);
  vsnprintf(sbuf, sizeof(sbuf), s, ap);
  va_end(ap);
  msg(sbuf);
}

void emsg(const char *s) {
  UndoInProgress = FALSE;
  RedrawingDisabled = FALSE;

  if (P(P_EB)) {
    beep();
  }
  gotocmdline(YES, NUL);
  outstr(T_TI);
  outstr(s);
  outstr(T_TP);
  flushbuf();
}

void wait_return(void) {
  char c;

  outstr("Press RETURN to continue");
  flushbuf();
  do {
    c = vgetc();
  } while (c != '\r' && c != '\n');

  s_clear();
}
