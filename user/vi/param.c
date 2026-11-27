/*
 * STEVIE - user-settable parameters (:set).
 */

#include "stevie.h"

struct param params[] = {
    {"tabstop", "ts", 8, P_NUM},
    {"scroll", "scroll", 12, P_NUM},
    {"report", "report", 5, P_NUM},
    {"lines", "lines", 24, P_NUM},

    {"vbell", "vb", TRUE, P_BOOL},
    {"showmatch", "sm", FALSE, P_BOOL},
    {"wrapscan", "ws", TRUE, P_BOOL},
    {"errorbells", "eb", FALSE, P_BOOL},
    {"showmode", "mo", FALSE, P_BOOL},
    {"backup", "bk", FALSE, P_BOOL},
    {"return", "cr", TRUE, P_BOOL},
    {"list", "list", FALSE, P_BOOL},
    {"ignorecase", "ic", FALSE, P_BOOL},
    {"autoindent", "ai", FALSE, P_BOOL},
    {"number", "nu", FALSE, P_BOOL},

    {"", "", 0, 0},
};

static void showparms(bool_t all);

void doset(char *arg, bool_t inter) {
  int i;
  char *s = NULL;
  bool_t did_lines = FALSE;
  bool_t state = TRUE;

  if (arg == NULL) {
    showparms(FALSE);
    return;
  }
  if (strncmp(arg, "all", 3) == 0) {
    showparms(TRUE);
    return;
  }
  if (strncmp(arg, "no", 2) == 0) {
    state = FALSE;
    arg += 2;
  }
  for (i = 0; params[i].fullname[0] != NUL; i++) {
    s = params[i].fullname;
    if (strncmp(arg, s, strlen(s)) == 0) {
      break;
    }
    s = params[i].shortname;
    if (strncmp(arg, s, strlen(s)) == 0) {
      break;
    }
  }

  if (params[i].fullname[0] != NUL) {
    if (params[i].flags & P_NUM) {
      did_lines = (i == P_LI);
      if (inter && (arg[strlen(s)] != '=' || state == FALSE)) {
        emsg("Invalid set of numeric parameter");
      } else {
        params[i].value = atoi(arg + strlen(s) + 1);
        params[i].flags |= P_CHANGED;
      }
    } else {
      if (inter && (arg[strlen(s)] == '=')) {
        emsg("Invalid set of boolean parameter");
      } else {
        params[i].value = state;
        params[i].flags |= P_CHANGED;
      }
    }
  } else {
    if (inter) {
      emsg("Unrecognized 'set' option");
    }
  }

  if (did_lines) {
    if (P(P_LI) < 5) {
      P(P_LI) = 5;
    }
    Rows = P(P_LI);
    screenalloc();
    s_clear();
  }
  if (inter) {
    S_NOT_VALID;
  }

  if (P(P_TS) <= 0 || P(P_TS) > 32) {
    if (inter) {
      emsg("Invalid tab size specified");
    }
    P(P_TS) = 8;
    return;
  }
  if (P(P_SS) <= 0 || P(P_SS) > Rows) {
    if (inter) {
      emsg("Invalid scroll size specified");
    }
    P(P_SS) = Rows / 2 > 0 ? Rows / 2 : 1;
    return;
  }

  while (*arg != ' ' && *arg != '\t') {
    if (*arg == NUL) {
      return;
    }
    arg++;
  }
  while (*arg == ' ' || *arg == '\t') {
    arg++;
  }

  if (*arg) {
    doset(arg, TRUE);
  }
}

static void showparms(bool_t all) {
  struct param *p;
  char buf[64];

  gotocmdline(YES, NUL);
  outstr("Parameters:\r\n");

  for (p = &params[0]; p->fullname[0] != NUL; p++) {
    if (!all && ((p->flags & P_CHANGED) == 0)) {
      continue;
    }
    if (p->flags & P_BOOL) {
      snprintf(buf, sizeof(buf), "\t%s%s\r\n", (p->value ? "" : "no"),
               p->fullname);
    } else {
      snprintf(buf, sizeof(buf), "\t%s=%d\r\n", p->fullname, p->value);
    }
    outstr(buf);
  }
  wait_return();
}
