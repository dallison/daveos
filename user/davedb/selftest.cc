// SPDX-License-Identifier: Apache-2.0
// "davedb --self-test": checks the debugger against a program whose shape
// is known, which is davedb itself run as "davedb --self-test-child". The
// kernel smoke test starts davedb with no arguments at all, and that runs
// this too.

#include "selftest.h"

#include "arch/isa.h"
#include "command.h"
#include "debugger.h"
#include "image.h"
#include "line_editor.h"
#include "settings.h"
#include "terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <print>
#include <string>
#include <string_view>

// The debugged copy runs these. They are not inlined and not mangled, so
// the test can name them and knows what their arguments are.
extern "C" __attribute__((noinline, used)) int davedb_self_add(int a, int b) {
  volatile int sum = a + b;
  return sum;
}

extern "C" __attribute__((noinline, used)) int davedb_self_mul(int a, int b) {
  volatile int product = a * b;
  return product;
}

extern "C" __attribute__((noinline, used)) void davedb_self_crash(
    volatile int* where) {
  *where = 1;
}

struct SelfPoint {
  int x;
  int y;
};

SelfPoint g_self_point = {3, 4};
volatile int* volatile g_self_nowhere = nullptr;

namespace davedb {

int self_test_child() {
  int sum = davedb_self_add(20, 22);
  int product = davedb_self_mul(sum, 2);
  g_self_point.y = product;
  // A forked child inherits this program's text as the debugger left it.
  // Had a breakpoint instruction stayed in davedb_self_add, the child
  // would die there instead of exiting 0.
  pid_t kid = fork();
  if (kid == 0) {
    _exit(davedb_self_add(1, 2) == 3 ? 0 : 1);
  }
  int status = 0;
  if (kid < 0 || waitpid(kid, &status, 0) != kid || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    return 3;
  }
  davedb_self_crash(g_self_nowhere);
  return 0;
}

namespace {

constexpr const char* kSelf = "/bin/davedb";

bool g_failed = false;
// "--self-test=verbose" names each step on stderr before it runs, so a step
// that hangs or crashes is the last one named.
bool g_verbose = false;

void trace(std::string_view what) {
  if (g_verbose) {
    std::println(stderr, "davedb: self-test: {}", what);
  }
}

void fail_test(std::string_view what, std::string_view detail = {}) {
  g_failed = true;
  std::println(stderr, "davedb: self-test: {}", what);
  if (!detail.empty()) {
    std::println(stderr, "{}", detail);
  }
}

void expect(bool ok, std::string_view what, std::string_view detail = {}) {
  if (!ok) {
    fail_test(what, detail);
  }
}

// --- The two machines ---------------------------------------------------------

void test_arch() {
  bool narrow = false;
  const Isa& arm = Isa::native();
  expect(arm.name() == "aarch64", "native isa is aarch64");
  expect(arm.elf_machine() == 183, "aarch64 elf machine");
  expect(arm.breakpoint_size() == 4, "aarch64 breakpoint is 4 bytes");
  uint8_t brk[4] = {};
  arm.breakpoint_bytes(brk);
  expect(brk[0] == 0x00 && brk[1] == 0x00 && brk[2] == 0x20 && brk[3] == 0xd4,
         "aarch64 breakpoint is brk #0");
  expect(arm.link_register() == 30 && arm.frame_pointer() == 29,
         "aarch64 frame registers");
  expect(arm.return_value_name() == "x0", "aarch64 return register");
  // bl #0, little endian.
  uint8_t bl[4] = {0x00, 0x00, 0x00, 0x94};
  expect(arm.call_return(0x1000, bl) == 0x1004, "bl returns at pc+4");
  uint8_t nop[4] = {0x1f, 0x20, 0x03, 0xd5};
  expect(arm.call_return(0x1000, nop) == 0, "nop is not a call");
  expect(arm.call_site(0x1004) == 0x1000, "aarch64 call site is the bl");
  expect(register_number("x0", &narrow) == 0 && !narrow, "x0");
  expect(register_number("w1", &narrow) == 1 && narrow, "w1 is narrow");
  expect(register_name(29) == "x29", "x29's name");

  const Isa& x86 = Isa::find("x86_64");
  expect(x86.name() == "x86_64", "x86_64 isa");
  expect(x86.elf_machine() == 62, "x86_64 elf machine");
  expect(x86.breakpoint_size() == 1, "int3 is one byte");
  uint8_t int3[1] = {};
  x86.breakpoint_bytes(int3);
  expect(int3[0] == 0xcc, "breakpoint byte is int3");
  expect(x86.link_register() < 0, "x86_64 has no link register");
  expect(x86.frame_pointer() == 6 && x86.stack_pointer() == 7,
         "x86_64 frame and stack");
  expect(x86.return_value() == 0 && x86.return_value_name() == "rax",
         "x86_64 returns in rax");
  uint8_t rel[5] = {0xe8, 0x00, 0x00, 0x00, 0x00};
  expect(x86.call_return(0x1000, rel) == 0x1005, "call rel32 returns at pc+5");
  uint8_t rax_call[2] = {0xff, 0xd0};
  expect(x86.call_return(0x1000, rax_call) == 0x1002, "call *%rax");
  // call *0x0(%rip) is ff 15, but an absolute indirect call is
  // ff 14 25 disp32: ModRM rm asks for SIB, SIB base 5 with mod 0 is disp32.
  uint8_t abs_call[7] = {0xff, 0x14, 0x25, 0x00, 0x00, 0x00, 0x00};
  expect(x86.call_return(0x1000, abs_call) == 0x1007, "call [abs]");
  expect(x86.call_site(0x1005) == 0x1004, "x86_64 call site is inside the call");
  uint8_t ret[1] = {0xc3};
  expect(x86.is_return(ret), "ret");
  uint8_t frame[3] = {0x48, 0x89, 0xe5};
  expect(x86.establishes_frame(frame), "mov %rsp, %rbp establishes the frame");
  expect(x86.insn_size(frame) == 3, "mov %rsp, %rbp is 3 bytes");
  uint8_t sub[4] = {0x48, 0x83, 0xec, 0x10};
  expect(x86.insn_size(sub) == 4, "sub $16, %rsp is 4 bytes");
  uint8_t push[1] = {0x55};
  expect(x86.insn_size(push) == 1 && !x86.establishes_frame(push),
         "push %rbp is not the frame");
  narrow = false;
  expect(x86.register_number("rax", &narrow) == 0 && !narrow, "rax is 0");
  expect(x86.register_number("rdx", &narrow) == 1, "rdx is 1");
  expect(x86.register_number("rcx", &narrow) == 2, "rcx is 2");
  expect(x86.register_number("eax", &narrow) == 0 && narrow, "eax is narrow rax");
  expect(x86.register_number("rip", &narrow) == 16, "rip is 16");
  expect(x86.register_name(6) == "rbp" && x86.register_name(7) == "rsp",
         "rbp and rsp names");
  expect(x86.register_name(16) == "rip", "rip's name");
}

// --- The program file ---------------------------------------------------------

void test_image() {
  expect(demangle("_Z3addii") == "add", "demangle a plain function");
  expect(demangle("_ZN1S3getEi") == "S::get", "demangle a member function");
  expect(demangle("_ZN6davedb8Debugger6resumeEv") ==
             "davedb::Debugger::resume",
         "demangle a nested name");
  expect(demangle("main") == "main", "demangle leaves C names alone");
  expect(path_ends_with("/a/b/selftest.cc", "selftest.cc") &&
             !path_ends_with("/a/b/myselftest.cc", "selftest.cc"),
         "source path matching");

  auto image = Image::load(kSelf);
  if (!image) {
    fail_test("load image", image.error().message);
    return;
  }
  const Symbol* add = image->find_symbol("davedb_self_add");
  const Symbol* mul = image->find_symbol("davedb_self_mul");
  if (add == nullptr || mul == nullptr || !add->func || !mul->func) {
    fail_test("function symbols missing");
    return;
  }
  expect(reinterpret_cast<uint64_t>(&davedb_self_add) - add->value ==
             reinterpret_cast<uint64_t>(&davedb_self_mul) - mul->value,
         "load bias differs between two functions");
  const Function* fn = image->function_at(add->value);
  expect(fn != nullptr && fn->name == "davedb_self_add",
         "DWARF function at davedb_self_add");
  expect(image->name_at(add->value + 4) == "davedb_self_add",
         "name lookup inside a function");
  expect(image->find_symbol("davedb::self_test_child") != nullptr,
         "qualified C++ name in the symbol table");

  // crt0 is assembly with no line information, and nothing is at address 0.
  const Symbol* start = image->find_symbol("_start");
  expect(start != nullptr && image->line_at(start->value) == nullptr &&
             image->after_prologue(start->value) == start->value,
         "code without line rows borrows no other function's line");
  expect(image->name_at(0).empty() && image->line_at(0) == nullptr,
         "address 0 is in no function");

  // The stub a call to a shared library goes through is named after it.
  const Symbol* stub = image->find_symbol("fork@plt");
  expect(stub != nullptr && image->name_at(stub->value + 8) == "fork@plt" &&
             image->line_at(stub->value) == nullptr,
         "procedure linkage stubs are named");

  uint64_t body = image->after_prologue(add->value);
  const LineEntry* row = image->line_at(body);
  expect(row != nullptr && row->line > 0 &&
             path_ends_with(image->file_name(row->file), "selftest.cc"),
         "line row for davedb_self_add");
  expect(image->line_at(add->value) == row,
         "prologue belongs to the function's first line");
  if (row != nullptr) {
    auto places = image->addresses_for_line("selftest.cc", row->line);
    expect(places.size() == 1 && places.front() == body,
           "FILE:LINE finds the line's address");
  }

  const Variable* sum = image->variable_at("sum", body);
  expect(sum != nullptr && sum->kind != LocKind::None, "local sum has a place");
  if (sum != nullptr) {
    const Type* type = image->type(image->strip_type(sum->type));
    expect(type != nullptr && type->kind == TypeKind::Signed &&
               type->size == 4 && image->type_name(sum->type) ==
                                      "volatile int",
           "local sum is a volatile int");
  }
  int point = image->find_type("SelfPoint");
  const Type* point_type = image->type(point);
  expect(point_type != nullptr && point_type->kind == TypeKind::Struct &&
             point_type->members.size() == 2 &&
             point_type->members[1].name == "y" &&
             point_type->members[1].offset == 4,
         "struct SelfPoint and its members");
}

// --- The command table --------------------------------------------------------

void check_table(std::span<const CommandSpec> table, std::string_view path) {
  for (const CommandSpec& spec : table) {
    std::string name = std::format("{}{}", path, spec.name);
    expect(spec.handler != nullptr || !spec.subcommands.empty(),
           "command has nothing to run", name);
    expect(!spec.summary.empty() && !spec.usage.empty(),
           "command lacks help text", name);
    // Every name and alias must find its own row.
    auto self = find_command(table, spec.name, "command");
    expect(self && *self == &spec, "command name is shadowed", name);
    std::string_view rest = spec.aliases;
    while (!rest.empty()) {
      std::string_view alias = first_word(rest, &rest);
      auto found = find_command(table, alias, "command");
      expect(found && *found == &spec, "alias finds another command",
             std::format("{} ({})", name, alias));
    }
    check_table(spec.subcommands, name + " ");
  }
}

void test_commands() {
  std::span<const CommandSpec> table = command_table();
  check_table(table, "");
  auto is = [&](std::string_view word, std::string_view name) {
    auto found = find_command(table, word, "command");
    return found && (*found)->name == name;
  };
  expect(is("b", "break") && is("s", "step") && is("c", "continue"),
         "one-letter aliases");
  expect(is("cont", "continue") && is("backt", "backtrace") &&
             is("fin", "finish"),
         "unique prefixes");
  auto ambiguous = find_command(table, "st", "command");
  expect(!ambiguous &&
             ambiguous.error().message.find("Ambiguous") != std::string::npos &&
             ambiguous.error().message.find("stepi") != std::string::npos,
         "ambiguous prefix is reported with its candidates");
  expect(!find_command(table, "frobnicate", "command"), "unknown command");

  Settings settings;
  std::string_view rest;
  auto list = Settings::find("listsize 5", &rest);
  expect(list && rest == "5" && settings.set(**list, rest) &&
             settings.number(SettingId::ListSize) == 5,
         "set an integer setting");
  auto hist = Settings::find("history size 20", &rest);
  expect(hist && (*hist)->id == SettingId::HistorySize && rest == "20",
         "two-word setting name");
  expect(list && !settings.set(**list, "many"), "bad setting value refused");
  auto radix = Settings::find("output-radix 7", &rest);
  expect(radix && !settings.set(**radix, rest), "enum setting checks choices");
}

// --- The line editor ----------------------------------------------------------

// Types |keys| at an editor reading from a pipe and returns the line.
std::string edit(LineEditor& editor, int write_fd, std::string_view keys) {
  if (write(write_fd, keys.data(), keys.size()) !=
      static_cast<ssize_t>(keys.size())) {
    return "<write failed>";
  }
  LineResult r = editor.read_line("> ");
  if (r.status == LineStatus::Eof) {
    return "<eof>";
  }
  if (r.status == LineStatus::Interrupted) {
    return "<interrupted>";
  }
  return r.text;
}

void test_editor() {
  int fds[2];
  int sink = open("/dev/null", O_WRONLY);
  if (pipe(fds) != 0 || sink < 0) {
    fail_test("cannot make a pipe for the editor test");
    return;
  }
  {
    Terminal term(fds[0], sink);
    term.force_interactive(40, 24);
    History history;
    history.add("first command");
    history.add("second thing");
    LineEditor editor(term, history);
    editor.set_completer([](std::string_view line, size_t cursor) {
      Completion c;
      std::string_view word = line.substr(0, cursor);
      for (std::string_view name : {"break", "backtrace", "continue"}) {
        if (name.starts_with(word)) {
          c.candidates.emplace_back(name);
        }
      }
      return c;
    });
    auto check = [&](std::string_view keys, std::string_view want,
                     std::string_view what) {
      trace(std::format("line editor: {}", what));
      std::string got = edit(editor, fds[1], keys);
      expect(got == want, std::format("line editor: {}", what),
             std::format("  wanted \"{}\", got \"{}\"", want, got));
    };
    check("hello\x01X\x05Y\r", "XhelloY", "C-a and C-e");
    check("ac\x1b[Db\r", "abc", "Left arrow");
    check("abc\x1b[H\x1b[3~\r", "bc", "Home and Delete");
    check("abc\x02\x02\x04\r", "ac", "C-b and C-d");
    check("ab\x14\r", "ba", "C-t transposes");
    check("one two three\x1b" "b\x1b\x7f\x05 \x19\r", "one three two ",
          "M-b, M-Backspace, C-y");
    check("one two\x01\x1b" "d\x19\x19\r", "oneone two", "M-d, C-y twice");
    check("abcdef\x02\x02\x02\x0bX\r", "abcX", "C-k");
    check("abc def\x17x\r", "abc x", "C-w");
    check("abc\x15z\r", "z", "C-u");
    check("word\x01\x1bu\r", "WORD", "M-u");
    check("\xc3\xa9t\xc3\xa9\x7f\x7fok\r", "\xc3\xa9ok",
          "Backspace over UTF-8");
    check("\x1b[A\r", "second thing", "Up recalls the last line");
    check("\x1b[A\x1b[A\r", "first command", "Up twice");
    check("draft\x1b[A\x1b[B\r", "draft", "Down returns to the draft");
    check("\x12" "fir\r", "first command", "C-r incremental search");
    check("\x12th\x05!\r", "second thing!", "C-r then keep editing");
    check("br\t\r", "break ", "Tab completes a unique prefix");
    check("b\t\tr\t0\r", "break 0", "Tab on an ambiguous prefix");
    check("c\tnow\r", "continue now", "Tab completes and adds a space");
    check("a long line that wraps past the forty column margin "
          "here\x01\x1b" "f\x1b" "f!\r",
          "a long! line that wraps past the forty column margin here",
          "editing a wrapped line");
    check("gone\x03", "<interrupted>", "C-c abandons the line");
    check("\x04", "<eof>", "C-d on an empty line");
  }
  close(fds[0]);
  close(fds[1]);
  close(sink);
}

// --- A live session -----------------------------------------------------------

struct Session {
  Terminal term;
  Output out;
  Settings settings;
  Debugger dbg;
  Interpreter shell;
  std::string log;

  explicit Session(int null_fd)
      : term(null_fd, null_fd),
        out(term),
        dbg(settings, out),
        shell(dbg, out, term, settings) {}

  // Runs a command and returns what it printed, error included.
  std::string run(std::string_view command) {
    trace(std::format("(davedb) {}", command));
    std::string text;
    out.capture(&text);
    auto ok = shell.execute(command, false);
    out.capture(nullptr);
    if (!ok) {
      text += ok.error().message + "\n";
    }
    log += std::format("(davedb) {}\n{}", command, text);
    return text;
  }

  // The command must print |want| somewhere.
  void want(std::string_view command, std::string_view want) {
    std::string text = run(command);
    if (text.find(want) == std::string::npos) {
      fail_test(std::format("\"{}\" did not print \"{}\"", command, want),
                text);
    }
  }
};

void test_session() {
  int null_fd = open("/dev/null", O_RDWR);
  if (null_fd < 0) {
    fail_test("cannot open /dev/null");
    return;
  }
  {
    Session s(null_fd);
    s.want("run", "No program loaded");
    s.want(std::format("file {}", kSelf), "Reading symbols");
    s.want("print 6 * 7 + (1 << 4)", "$1 = 58");
    s.want("print/x 255", "$2 = 0xff");
    s.want("print $1 + $", "$3 = 313");
    s.want("set $answer = 42", "");
    s.want("print $answer / 0", "Division by zero");
    s.want("print sizeof(SelfPoint)", "= 8");
    s.want("step", "The program is not being run");
    s.want("print g_self_point", "cannot be read: the program is not");
    s.want("print davedb_self_mul", "<davedb_self_mul>");
    s.want("set args --self-test-child", "");
    s.want("break *davedb_self_add", "Breakpoint 1 at");
    s.want("tbreak davedb_self_mul", "Temporary breakpoint 2 at");
    s.want("info breakpoints", "davedb_self_mul");

    s.want("run", "Breakpoint 1, ");
    if (!s.dbg.live()) {
      fail_test("the program did not stop at the first breakpoint", s.log);
      close(null_fd);
      return;
    }
    const Registers& regs = s.dbg.inferior().regs();
    expect(regs.regs[0] == 20 && regs.regs[1] == 22,
           "arguments in x0 and x1 at davedb_self_add", s.log);
    expect(s.log.find("no program text mapped") == std::string::npos,
           "the program's mappings are read from /proc", s.log);
    s.want("info proc", kSelf);
    s.want("print $pc", "<davedb_self_add>");
    s.want("print $pc + 4", "<davedb_self_add+4>");
    s.want("print $x0 + $x1", "= 42");
    s.want("info registers pc", "davedb_self_add");
    s.want("backtrace", "#0  ");
    s.want("backtrace", "davedb::self_test_child");
    s.want("up", "#1  ");
    s.want("print $pc == 0", "= 0");
    s.want("down", "#0  ");
    s.want("x/2xw $pc", "<davedb_self_add>:");
    s.want("x/2i $pc", "=> 0x");
    s.want("x/2i $pc", "<davedb_self_add+4>:");
    s.want("print g_self_point", "{x = 3, y = 4}");
    s.want("print g_self_point.x + g_self_point.y", "= 7");
    s.want("print &g_self_point", "(SelfPoint *) 0x");
    s.want("print *&g_self_point.y", "= 4");
    s.want("set var g_self_point.x = 9", "");
    s.want("print g_self_point.x", "= 9");
    s.want("whatis g_self_point", "type = SelfPoint");
    s.want("ptype SelfPoint", "int y;");
    s.want("print nosuchname", "No symbol \"nosuchname\"");
    s.want("x/1xg 8", "cannot access memory at 0x8");
    s.want("stepi", "davedb_self_add");
    s.want("display/x $x0", "1: $x0 = 0x14");

    s.want("finish", "Run till exit");
    s.want("print $x0", "= 42");
    s.want("undisplay 1", "");
    s.want("continue", "Temporary breakpoint 2, ");
    s.want("info breakpoints", "davedb_self_add");
    expect(s.run("info breakpoints").find("davedb_self_mul") ==
               std::string::npos,
           "the temporary breakpoint was deleted after its hit", s.log);
    s.want("next", "");
    s.want("print product", "= 84");
    s.want("info locals", "product = 84");
    s.want("info frame", "called by frame at");

    // On through the fork, with breakpoint 1 still set in the function the
    // forked child calls, to the deliberate fault.
    s.want("continue", "Program received signal SIGSEGV");
    expect(s.dbg.live(), "the program survives to report its fault", s.log);
    s.want("backtrace", "davedb_self_crash");
    s.want("print g_self_point.y", "= 84");
    s.want("info program", "SIGSEGV");
    // Passing the signal on is what kills it.
    s.want("continue", "Program terminated with signal SIGSEGV");
    expect(!s.dbg.live(), "the program is gone after the fatal signal", s.log);

    // Again, with a condition that is never true, and no pass of SIGSEGV:
    // the fault stops the program, and it is killed from here.
    s.want("delete 1", "");
    s.want("break *davedb_self_add if $x0 == 1", "Breakpoint 3 at");
    s.want("run", "Program received signal SIGSEGV");
    expect(s.log.rfind("Breakpoint 3, ") == std::string::npos,
           "a false condition does not stop the program", s.log);
    s.want("info breakpoints", "stop only if $x0 == 1");
    s.want("kill", "[Program killed]");
    expect(!s.dbg.live(), "kill ends the program", s.log);

    // "start" stops in main, and "until"/"advance" reach a named place.
    s.want("delete", "");
    s.want("start", "main ()");
    s.want("advance davedb_self_mul", "davedb_self_mul");
    s.want("backtrace", "#1  ");
    s.want("kill", "[Program killed]");
  }
  close(null_fd);
}

}  // namespace

int run_self_test(bool verbose) {
  g_verbose = verbose;
  /* Safety images deny ptrace. The smoke run still starts davedb. */
  pid_t probe = fork();
  if (probe == 0) {
    if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) < 0) {
      _exit(errno == EPERM ? 2 : 1);
    }
    _exit(0);
  }
  if (probe > 0) {
    int st = 0;
    if (waitpid(probe, &st, 0) == probe && WIFEXITED(st) &&
        WEXITSTATUS(st) == 2) {
      std::println("davedb: ptrace denied");
      return 0;
    }
  }
  trace("architectures");
  test_arch();
  trace("program file");
  test_image();
  trace("command table");
  test_commands();
  test_editor();
  if (!g_failed) {
    test_session();
  }
  if (g_failed) {
    return 1;
  }
  std::println("davedb: self-test ok");
  return 0;
}

}  // namespace davedb
