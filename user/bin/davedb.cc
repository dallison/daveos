// SPDX-License-Identifier: Apache-2.0
// /bin/davedb — debugger for DaveOS processes.
//
//   davedb program [args...]
//   davedb -c "break main; cont; bt; quit" program [args...]
//   davedb -p pid
//
// Software breakpoints are a brk instruction. The kernel leaves the pc on
// that instruction and stops a traced task with SIGTRAP. Continuing restores
// the original instruction, single-steps it, and plants the brk again.
// Line numbers and variables come from DaveCC's DWARF 4.

#include "davedb_dwarf.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <print>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kBrkInsn = 0xD4200000u;

extern "C" __attribute__((noinline, used)) int davedb_self_add(int a, int b) {
  volatile int sum = a + b;
  return sum;
}

extern "C" __attribute__((noinline, used)) int davedb_self_mul(int a, int b) {
  volatile int product = a * b;
  return product;
}

std::string hex(uint64_t v) {
  char buf[32];
  snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
  return buf;
}

const char* sig_name(int sig) {
  switch (sig) {
    case SIGTRAP:
      return "SIGTRAP";
    case SIGSTOP:
      return "SIGSTOP";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGILL:
      return "SIGILL";
    case SIGKILL:
      return "SIGKILL";
    case SIGINT:
      return "SIGINT";
    default:
      return nullptr;
  }
}

struct Stop {
  bool exited = false;
  bool stopped = false;
  int status = 0;
  int sig = 0;
  int event = 0;
  uint64_t tid = 0;
  user_pt_regs regs{};
};

struct Brk {
  int id = 0;
  uint64_t addr = 0;
  uint32_t saved = 0;
  bool temp = false;
  bool planted = false;
};

class Session {
 public:
  pid_t pid = -1;
  DbImage image;
  uint64_t bias = 0;
  Stop stop;
  std::vector<Brk> breaks;
  int next_id = 1;
  std::string prog;

  uint64_t file_addr(uint64_t runtime) const { return runtime - bias; }
  uint64_t runtime_addr(uint64_t file) const { return file + bias; }

  bool read_regs(user_pt_regs* regs) {
    iovec iov{};
    iov.iov_base = regs;
    iov.iov_len = sizeof(*regs);
    return ptrace(PTRACE_GETREGSET, pid,
                  reinterpret_cast<void*>(static_cast<intptr_t>(NT_PRSTATUS)),
                  &iov) == 0;
  }

  bool wait_stop() {
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w < 0) {
      std::println(stderr, "davedb: wait: {}", strerror(errno));
      return false;
    }
    stop = Stop{};
    stop.status = st;
    if (WIFEXITED(st) || WIFSIGNALED(st)) {
      stop.exited = true;
      return true;
    }
    if (!WIFSTOPPED(st)) {
      return false;
    }
    stop.stopped = true;
    stop.sig = WSTOPSIG(st);
    stop.event = (st >> 16) & 0xff;
    uint64_t msg = 0;
    if (ptrace(PTRACE_GETEVENTMSG, pid, nullptr, &msg) == 0 && stop.event == 0) {
      stop.tid = msg;
    }
    if (!read_regs(&stop.regs)) {
      std::println(stderr, "davedb: getregset: {}", strerror(errno));
      return false;
    }
    return true;
  }

  bool read_word(uint64_t addr, uint64_t* out) {
    long w = ptrace(PTRACE_PEEKDATA, pid,
                    reinterpret_cast<void*>(addr & ~7ull), nullptr);
    *out = static_cast<uint64_t>(w);
    return true;
  }

  bool read_insn(uint64_t addr, uint32_t* out) {
    if ((addr & 3) != 0) {
      return false;
    }
    uint64_t word = 0;
    if (!read_word(addr, &word)) {
      return false;
    }
    *out = (addr & 4) != 0 ? static_cast<uint32_t>(word >> 32)
                           : static_cast<uint32_t>(word);
    return true;
  }

  bool write_insn(uint64_t addr, uint32_t insn) {
    if ((addr & 3) != 0) {
      return false;
    }
    uint64_t aligned = addr & ~7ull;
    uint64_t word = 0;
    if (!read_word(aligned, &word)) {
      return false;
    }
    if ((addr & 4) != 0) {
      word = (word & 0xffffffffull) | (static_cast<uint64_t>(insn) << 32);
    } else {
      word = (word & 0xffffffff00000000ull) | insn;
    }
    return ptrace(PTRACE_POKEDATA, pid, reinterpret_cast<void*>(aligned),
                  reinterpret_cast<void*>(static_cast<uintptr_t>(word))) == 0;
  }

  Brk* find_addr(uint64_t addr) {
    for (Brk& b : breaks) {
      if (b.addr == addr) {
        return &b;
      }
    }
    return nullptr;
  }

  bool plant(Brk* b) {
    if (b->planted) {
      return true;
    }
    if (!write_insn(b->addr, kBrkInsn)) {
      std::println(stderr, "davedb: poke {}: {}", hex(b->addr), strerror(errno));
      return false;
    }
    b->planted = true;
    return true;
  }

  bool unplant(Brk* b) {
    if (!b->planted) {
      return true;
    }
    if (!write_insn(b->addr, b->saved)) {
      return false;
    }
    b->planted = false;
    return true;
  }

  bool add_break(uint64_t addr, bool temp) {
    if ((addr & 3) != 0) {
      std::println(stderr, "davedb: breakpoint address is not aligned");
      return false;
    }
    if (Brk* existing = find_addr(addr)) {
      if (!temp) {
        existing->temp = false;
      }
      return true;
    }
    uint32_t saved = 0;
    if (!read_insn(addr, &saved)) {
      return false;
    }
    breaks.push_back(Brk{next_id++, addr, saved, temp, false});
    if (!stop.stopped || stop.regs.pc != addr) {
      return plant(&breaks.back());
    }
    return true;
  }

  bool set_options() {
    uintptr_t opts = PTRACE_O_TRACEEXEC | PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK |
                     PTRACE_O_TRACEVFORK;
    return ptrace(PTRACE_SETOPTIONS, pid, nullptr,
                  reinterpret_cast<void*>(opts)) == 0;
  }

  bool launch(char** argv) {
    prog = argv[0];
    pid = fork();
    if (pid < 0) {
      std::println(stderr, "davedb: fork: {}", strerror(errno));
      return false;
    }
    if (pid == 0) {
      if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) < 0) {
        _exit(127);
      }
      raise(SIGSTOP);
      execvp(argv[0], argv);
      _exit(127);
    }
    if (!wait_stop() || !stop.stopped) {
      std::println(stderr, "davedb: child did not stop");
      return false;
    }
    if (!set_options()) {
      std::println(stderr, "davedb: setoptions: {}", strerror(errno));
      return false;
    }
    if (ptrace(PTRACE_CONT, pid, nullptr, nullptr) != 0) {
      std::println(stderr, "davedb: cont: {}", strerror(errno));
      return false;
    }
    if (!wait_stop()) {
      return false;
    }
    if (stop.exited) {
      int code = WIFEXITED(stop.status) ? WEXITSTATUS(stop.status) : -1;
      std::println(stderr, "davedb: {} failed to start (exit {})", prog, code);
      return false;
    }
    if (!db_load_image(prog.c_str(), &image)) {
      std::println(stderr, "davedb: {}: {}", prog, image.error);
      return false;
    }
    bias = bias_from_maps();
    return true;
  }

  bool attach(pid_t target) {
    pid = target;
    if (ptrace(PTRACE_ATTACH, pid, nullptr, nullptr) != 0) {
      std::println(stderr, "davedb: attach {}: {}", pid, strerror(errno));
      return false;
    }
    if (!wait_stop() || !stop.stopped) {
      std::println(stderr, "davedb: attach did not stop");
      return false;
    }
    if (!set_options()) {
      return false;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/exe", pid);
    char exe[256];
    ssize_t n = readlink(path, exe, sizeof(exe) - 1);
    if (n < 0) {
      std::println(stderr, "davedb: /proc/{}/exe: {}", pid, strerror(errno));
      return false;
    }
    exe[n] = 0;
    prog = exe;
    if (!db_load_image(prog.c_str(), &image)) {
      std::println(stderr, "davedb: {}: {}", prog, image.error);
      return false;
    }
    bias = bias_from_maps();
    return true;
  }

  uint64_t bias_from_maps() const {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE* f = fopen(path, "r");
    if (f == nullptr) {
      return 0;
    }
    const char* base = strrchr(prog.c_str(), '/');
    base = base != nullptr ? base + 1 : prog.c_str();
    char line[512];
    uint64_t start = 0;
    bool found = false;
    while (fgets(line, sizeof(line), f) != nullptr) {
      unsigned long long lo = 0;
      unsigned long long hi = 0;
      char perms[8] = {};
      if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) {
        continue;
      }
      if (strchr(perms, 'x') == nullptr || strstr(line, base) == nullptr) {
        continue;
      }
      if (!found || lo < start) {
        start = lo;
        found = true;
      }
    }
    fclose(f);
    if (!found) {
      return 0;
    }
    return start - image.load_vaddr;
  }

  bool singlestep() {
    if (ptrace(PTRACE_SINGLESTEP, pid, nullptr, nullptr) != 0) {
      std::println(stderr, "davedb: singlestep: {}", strerror(errno));
      return false;
    }
    return wait_stop();
  }

  bool resume(bool one_step) {
    if (!stop.stopped) {
      return false;
    }
    Brk* here = find_addr(stop.regs.pc);
    if (here != nullptr) {
      if (!unplant(here)) {
        return false;
      }
      if (!singlestep()) {
        return false;
      }
      if (stop.stopped && !plant(here)) {
        return false;
      }
      if (stop.exited || one_step) {
        retire_temp();
        return true;
      }
    }
    if (stop.stopped) {
      for (Brk& b : breaks) {
        if (!b.planted && b.addr != stop.regs.pc && !plant(&b)) {
          return false;
        }
      }
    }
    int req = one_step ? PTRACE_SINGLESTEP : PTRACE_CONT;
    if (ptrace(req, pid, nullptr, nullptr) != 0) {
      std::println(stderr, "davedb: resume: {}", strerror(errno));
      return false;
    }
    if (!wait_stop()) {
      return false;
    }
    retire_temp();
    return true;
  }

  void retire_temp() {
    if (!stop.stopped) {
      return;
    }
    for (size_t i = 0; i < breaks.size();) {
      Brk& b = breaks[i];
      if (b.temp && b.addr == stop.regs.pc) {
        (void)unplant(&b);
        breaks.erase(breaks.begin() + static_cast<std::ptrdiff_t>(i));
        continue;
      }
      i++;
    }
  }

  bool step_over() {
    if (!stop.stopped) {
      return false;
    }
    uint32_t insn = 0;
    if (Brk* here = find_addr(stop.regs.pc)) {
      insn = here->saved;
    } else if (!read_insn(stop.regs.pc, &insn)) {
      return false;
    }
    bool call = (insn & 0xfc000000u) == 0x94000000u ||
                (insn & 0xfffffc1fu) == 0xd63f0000u;
    if (!call) {
      return resume(true);
    }
    return add_break(stop.regs.pc + 4, true) && resume(false);
  }

  void show_stop() const {
    if (stop.exited) {
      if (WIFEXITED(stop.status)) {
        std::println("process {} exited {}", pid, WEXITSTATUS(stop.status));
      } else {
        std::println("process {} killed by signal {}", pid, WTERMSIG(stop.status));
      }
      return;
    }
    uint64_t pc = stop.regs.pc;
    uint64_t fa = file_addr(pc);
    std::string name = db_name_at(image, fa);
    const DbLine* ln = db_line_at(image, fa);
    const char* sn = sig_name(stop.sig);
    std::print("stopped pid {} tid {} {} at {}", pid, stop.tid,
               sn != nullptr ? sn : "signal", hex(pc));
    if (!name.empty()) {
      std::print(" in {}", name);
    }
    if (ln != nullptr) {
      const char* file = ln->file.c_str();
      const char* base = strrchr(file, '/');
      std::print(" ({}:{})", base != nullptr ? base + 1 : file, ln->line);
    }
    if (stop.event != 0) {
      std::print(" event {}", stop.event);
    }
    std::println("");
  }

  void cmd_regs() const {
    const user_pt_regs& r = stop.regs;
    for (int i = 0; i < 31; i++) {
      std::println("x{} {}", i, hex(r.regs[i]));
    }
    std::println("sp  {}", hex(r.sp));
    std::println("pc  {}", hex(r.pc));
    std::println("pstate {}", hex(r.pstate));
  }

  bool peek(uint64_t addr, uint64_t* out) { return read_word(addr, out); }

  void cmd_bt() {
    if (!stop.stopped) {
      return;
    }
    auto frame = [&](int n, uint64_t pc) {
      uint64_t fa = file_addr(pc);
      std::string name = db_name_at(image, fa);
      const DbLine* ln = db_line_at(image, fa);
      std::print("#{} {} {}", n, hex(pc), name.empty() ? "?" : name.c_str());
      if (ln != nullptr) {
        const char* base = strrchr(ln->file.c_str(), '/');
        std::print(" {}:{}", base != nullptr ? base + 1 : ln->file.c_str(), ln->line);
      }
      std::println("");
    };
    frame(0, stop.regs.pc);
    uint64_t fp = stop.regs.regs[29];
    uint64_t prev = stop.regs.pc;
    for (int n = 1; n < 32; n++) {
      if (fp < 0x1000 || (fp & 7) != 0) {
        break;
      }
      uint64_t next_fp = 0;
      uint64_t ret = 0;
      if (!peek(fp, &next_fp) || !peek(fp + 8, &ret)) {
        break;
      }
      if (ret == 0 || ret == prev) {
        break;
      }
      frame(n, ret);
      if (next_fp <= fp) {
        break;
      }
      prev = ret;
      fp = next_fp;
    }
  }

  void cmd_threads() const {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", pid);
    DIR* d = opendir(path);
    if (d == nullptr) {
      std::println(stderr, "davedb: {}: {}", path, strerror(errno));
      return;
    }
    while (dirent* ent = readdir(d)) {
      if (ent->d_name[0] == '.') {
        continue;
      }
      std::println("thread {}", ent->d_name);
    }
    closedir(d);
  }

  void cmd_list() const {
    if (!stop.stopped) {
      return;
    }
    const DbLine* ln = db_line_at(image, file_addr(stop.regs.pc));
    if (ln == nullptr) {
      std::println("no line information");
      return;
    }
    std::println("{}:{}", ln->file, ln->line);
    FILE* f = fopen(ln->file.c_str(), "r");
    if (f == nullptr) {
      return;
    }
    char buf[512];
    int row = 1;
    int from = ln->line > 3 ? ln->line - 3 : 1;
    int to = ln->line + 3;
    while (fgets(buf, sizeof(buf), f) != nullptr) {
      if (row >= from && row <= to) {
        std::print("{} {} {}", row == ln->line ? ">" : " ", row, buf);
        if (buf[0] != '\0' && buf[strlen(buf) - 1] != '\n') {
          std::println("");
        }
      }
      if (row > to) {
        break;
      }
      row++;
    }
    fclose(f);
  }

  void cmd_print(const std::string& name) {
    if (!stop.stopped) {
      return;
    }
    const DbVar* v = db_var_at(image, name.c_str(), file_addr(stop.regs.pc));
    if (v == nullptr) {
      std::println("{} has no location here", name);
      return;
    }
    uint64_t value = 0;
    if (v->kind == kDbReg) {
      if (v->reg < 0 || v->reg > 30) {
        std::println("{} is in an unknown register", name);
        return;
      }
      value = stop.regs.regs[v->reg];
      std::println("{} = {} (x{})", name, hex(value), v->reg);
      return;
    }
    uint64_t addr = 0;
    if (v->kind == kDbFbreg) {
      addr = stop.regs.regs[29] + static_cast<uint64_t>(v->offset);
    } else if (v->kind == kDbAddr) {
      addr = runtime_addr(static_cast<uint64_t>(v->offset));
    } else if (v->kind == kDbBreg) {
      if (v->reg < 0 || v->reg > 30) {
        return;
      }
      addr = stop.regs.regs[v->reg] + static_cast<uint64_t>(v->offset);
    } else {
      std::println("{} has an unsupported location", name);
      return;
    }
    if (!peek(addr, &value)) {
      std::println("cannot read {}", hex(addr));
      return;
    }
    std::println("{} = {} at {}", name, hex(value), hex(addr));
  }

  bool resolve_break(const std::string& spec, uint64_t* addr) {
    if (!spec.empty() && spec[0] == '*') {
      *addr = strtoull(spec.c_str() + 1, nullptr, 0);
      return true;
    }
    if (!spec.empty() && (spec[0] == '0' || (spec[0] >= '1' && spec[0] <= '9'))) {
      *addr = strtoull(spec.c_str(), nullptr, 0);
      return true;
    }
    if (const DbFunc* f = nullptr; true) {
      for (const DbFunc& fn : image.funcs) {
        if (fn.name == spec) {
          *addr = runtime_addr(fn.lo);
          return true;
        }
      }
    }
    if (const DbSym* s = db_find_sym(image, spec.c_str())) {
      *addr = runtime_addr(s->value);
      return true;
    }
    std::println(stderr, "davedb: no symbol {}", spec);
    return false;
  }

  void cmd_breaks() const {
    if (breaks.empty()) {
      std::println("no breakpoints");
      return;
    }
    for (const Brk& b : breaks) {
      std::string name = db_name_at(image, file_addr(b.addr));
      std::println("{} {} {}{}", b.id, hex(b.addr), name, b.temp ? " (temp)" : "");
    }
  }
};

std::string trim(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
    s.pop_back();
  }
  size_t i = 0;
  while (i < s.size() && s[i] == ' ') {
    i++;
  }
  return s.substr(i);
}

bool run_command(Session* s, const std::string& raw) {
  std::string line = trim(raw);
  if (line.empty() || line[0] == '#') {
    return true;
  }
  std::string cmd;
  std::string arg;
  size_t sp = line.find(' ');
  if (sp == std::string::npos) {
    cmd = line;
  } else {
    cmd = line.substr(0, sp);
    arg = trim(line.substr(sp + 1));
  }
  if (cmd == "quit" || cmd == "q") {
    if (s->pid > 0 && !s->stop.exited) {
      (void)ptrace(PTRACE_DETACH, s->pid, nullptr, nullptr);
    }
    return false;
  }
  if (cmd == "help" || cmd == "h") {
    std::println("break ADDR|symbol   plant a brk");
    std::println("delete ID");
    std::println("cont / step / next");
    std::println("regs / bt / threads / list / print NAME");
    std::println("quit");
    return true;
  }
  if (s->stop.exited && cmd != "bt" && cmd != "regs") {
    std::println("process has exited");
    return true;
  }
  if (cmd == "break" || cmd == "b") {
    uint64_t addr = 0;
    if (s->resolve_break(arg, &addr) && s->add_break(addr, false)) {
      std::println("breakpoint {} at {}", s->breaks.back().id, hex(addr));
    }
    return true;
  }
  if (cmd == "delete" || cmd == "d") {
    int id = atoi(arg.c_str());
    for (size_t i = 0; i < s->breaks.size(); i++) {
      if (s->breaks[i].id == id) {
        (void)s->unplant(&s->breaks[i]);
        s->breaks.erase(s->breaks.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
      }
    }
    std::println("no breakpoint {}", id);
    return true;
  }
  if (cmd == "info" || cmd == "breaks") {
    s->cmd_breaks();
    return true;
  }
  if (cmd == "cont" || cmd == "c") {
    if (s->resume(false)) {
      s->show_stop();
    }
    return true;
  }
  if (cmd == "step" || cmd == "s") {
    if (s->resume(true)) {
      s->show_stop();
    }
    return true;
  }
  if (cmd == "next" || cmd == "n") {
    if (s->step_over()) {
      s->show_stop();
    }
    return true;
  }
  if (cmd == "regs" || cmd == "r") {
    s->cmd_regs();
    return true;
  }
  if (cmd == "bt") {
    s->cmd_bt();
    return true;
  }
  if (cmd == "threads" || cmd == "t") {
    s->cmd_threads();
    return true;
  }
  if (cmd == "list" || cmd == "l") {
    s->cmd_list();
    return true;
  }
  if (cmd == "print" || cmd == "p") {
    s->cmd_print(arg);
    return true;
  }
  std::println("unknown command {}", cmd);
  return true;
}

void command_loop(Session* s, const std::string& script) {
  s->show_stop();
  std::string pending = script;
  for (;;) {
    std::string line;
    if (!pending.empty()) {
      size_t cut = pending.find_first_of(";\n");
      if (cut == std::string::npos) {
        line = pending;
        pending.clear();
      } else {
        line = pending.substr(0, cut);
        pending.erase(0, cut + 1);
      }
    } else {
      std::print("(davedb) ");
      fflush(stdout);
      char buf[512];
      if (fgets(buf, sizeof(buf), stdin) == nullptr) {
        break;
      }
      line = buf;
    }
    if (!run_command(s, line)) {
      break;
    }
    if (s->stop.exited && pending.empty()) {
      break;
    }
  }
}

bool self_fail(const char* msg) {
  std::println(stderr, "davedb: self-test: {}", msg);
  return false;
}

bool self_test() {
  DbImage image;
  if (!db_load_image("/bin/davedb", &image)) {
    std::println(stderr, "davedb: self-test: /bin/davedb: {}", image.error);
    return false;
  }
  const DbSym* add = db_find_sym(image, "davedb_self_add");
  const DbSym* mul = db_find_sym(image, "davedb_self_mul");
  if (add == nullptr || mul == nullptr || !add->func || !mul->func) {
    return self_fail("missing function symbols");
  }
  uint64_t bias_add =
      reinterpret_cast<uint64_t>(&davedb_self_add) - add->value;
  uint64_t bias_mul =
      reinterpret_cast<uint64_t>(&davedb_self_mul) - mul->value;
  if (bias_add != bias_mul) {
    return self_fail("symbol bias differs between functions");
  }
  uint64_t add_file = add->value;
  const DbFunc* fn = db_func_at(image, add_file);
  if (fn == nullptr || fn->name != "davedb_self_add") {
    return self_fail("DWARF subprogram missing at davedb_self_add");
  }
  bool lined = false;
  for (const DbLine& ln : image.lines) {
    if (ln.line > 0 && ln.addr >= fn->lo && ln.addr < fn->hi &&
        ln.file.size() >= 9 &&
        ln.file.compare(ln.file.size() - 9, 9, "davedb.cc") == 0) {
      lined = true;
      break;
    }
  }
  if (!lined) {
    return self_fail("no davedb.cc line in davedb_self_add");
  }
  bool saw_var = false;
  for (const DbVar& v : image.vars) {
    if (v.name == "sum" && v.lo >= fn->lo && v.hi <= fn->hi &&
        (v.kind == kDbFbreg || v.kind == kDbReg || v.kind == kDbBreg)) {
      saw_var = true;
      break;
    }
  }
  if (!saw_var) {
    return self_fail("local sum has no register or frame location");
  }

  pid_t child = fork();
  if (child < 0) {
    return self_fail("fork");
  }
  if (child == 0) {
    if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) < 0) {
      _exit(127);
    }
    raise(SIGSTOP);
    int got = davedb_self_add(20, 22);
    _exit(got == 42 ? 42 : 1);
  }

  Session s;
  s.pid = child;
  s.image = std::move(image);
  s.bias = bias_add;
  if (!s.wait_stop() || !s.stop.stopped || s.stop.sig != SIGSTOP) {
    return self_fail("child did not stop at startup");
  }
  if (!s.set_options()) {
    return self_fail("setoptions");
  }
  uint64_t addr = s.runtime_addr(add_file);
  if (!s.add_break(addr, false)) {
    return self_fail("plant breakpoint");
  }
  if (!s.resume(false) || !s.stop.stopped || s.stop.sig != SIGTRAP) {
    return self_fail("breakpoint was not hit");
  }
  if (s.stop.regs.pc != addr) {
    return self_fail("pc is not on the breakpoint");
  }
  if (s.stop.regs.regs[0] != 20 || s.stop.regs.regs[1] != 22) {
    return self_fail("arguments are not in x0 and x1");
  }
  if (db_name_at(s.image, s.file_addr(s.stop.regs.pc)) != "davedb_self_add") {
    return self_fail("backtrace name is not davedb_self_add");
  }
  bool saw_thread = false;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/task", s.pid);
  if (DIR* d = opendir(path)) {
    while (dirent* ent = readdir(d)) {
      if (ent->d_name[0] != '.') {
        saw_thread = true;
      }
    }
    closedir(d);
  }
  if (!saw_thread) {
    return self_fail("no thread in /proc/PID/task");
  }
  if (s.stop.tid == 0) {
    return self_fail("breakpoint stop did not name a thread");
  }
  if (!s.resume(true) || !s.stop.stopped) {
    return self_fail("single step off the breakpoint failed");
  }
  if (s.stop.regs.pc == addr) {
    return self_fail("step left the pc on the breakpoint");
  }
  if (!s.resume(false)) {
    return self_fail("continue");
  }
  if (!s.stop.exited || !WIFEXITED(s.stop.status) || WEXITSTATUS(s.stop.status) != 42) {
    return self_fail("child did not exit 42");
  }
  std::println("davedb: self-test ok");
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 0 || (argc >= 2 && strcmp(argv[1], "--self-test") == 0)) {
    return self_test() ? 0 : 1;
  }
  if (argc < 2) {
    std::println(stderr, "usage: davedb [-c script] program [args...]");
    std::println(stderr, "       davedb -p pid");
    return 1;
  }
  std::string script;
  int argi = 1;
  if (strcmp(argv[argi], "-c") == 0) {
    if (argc < 4) {
      std::println(stderr, "davedb: -c needs a script and a program");
      return 1;
    }
    script = argv[2];
    argi = 3;
  }
  Session s;
  bool ok = false;
  if (strcmp(argv[argi], "-p") == 0) {
    if (argi + 1 >= argc) {
      std::println(stderr, "davedb: -p needs a pid");
      return 1;
    }
    ok = s.attach(static_cast<pid_t>(atoi(argv[argi + 1])));
  } else {
    ok = s.launch(argv + argi);
  }
  if (!ok) {
    return 1;
  }
  command_loop(&s, script);
  return 0;
}
