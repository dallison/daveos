// SPDX-License-Identifier: Apache-2.0
// /bin/davedb — the DaveOS source-level debugger.
//
//   main.cc          options, start-up
//   command.*        the data-driven command processor
//   commands.cc      the command table and every command
//   line_editor.*    emacs-style line editing, history search, completion
//   terminal.*       keys in, paged output out
//   debugger.*       the session: run control, frames, locations, signals
//   expr.*           expressions over the stopped program
//   breakpoint.*     the breakpoint table
//   target.*         the process: ptrace, registers, memory
//   image.*          the program file: ELF symbols and DWARF
//   settings.*       the "set"/"show" variables
//   selftest.cc      "davedb --self-test"

#include "command.h"
#include "debugger.h"
#include "selftest.h"
#include "settings.h"
#include "target.h"
#include "terminal.h"

#include <unistd.h>

#include <cstdlib>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::string_view kVersion = "2.0";

struct OptionSpec {
  std::string_view name;
  std::string_view argument;  // shown in usage; empty: a flag
  std::string_view help;
};

constexpr OptionSpec kOptions[] = {
    {"-c", "COMMANDS", "run these commands first (\";\" separates them)"},
    {"-x", "FILE", "run the commands in FILE first"},
    {"-p", "PID", "attach to a running process"},
    {"-n", "", "do not read ~/.davedbrc"},
    {"--batch", "", "exit when the -c and -x commands are done"},
    {"--self-test", "", "check the debugger against itself"},
    {"--self-test=verbose", "", "the same, naming each step as it starts"},
    {"-v", "", "print the version"},
    {"-h", "", "print this"},
};

void usage(FILE* to) {
  std::println(to, "usage: davedb [OPTIONS] [PROGRAM [ARGUMENTS]]");
  for (const OptionSpec& o : kOptions) {
    std::println(to, "  {:<22}{}",
                 o.argument.empty() ? std::string(o.name)
                                    : std::format("{} {}", o.name, o.argument),
                 o.help);
  }
}

std::string read_file(const std::string& path, bool* ok) {
  std::string text;
  FILE* f = fopen(path.c_str(), "r");
  *ok = f != nullptr;
  if (f == nullptr) {
    return text;
  }
  char buf[1024];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    text.append(buf, n);
  }
  fclose(f);
  return text;
}

}  // namespace

int main(int argc, char** argv) {
  // The kernel smoke test starts davedb with an empty argument vector.
  if (argc == 0) {
    return davedb::run_self_test();
  }

  std::string script;
  std::string program;
  std::string program_args;
  int attach_pid = 0;
  bool read_rc = true;
  bool batch = false;

  int i = 1;
  for (; i < argc; i++) {
    std::string_view arg = argv[i];
    auto value = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::println(stderr, "davedb: {} needs an argument", arg);
        usage(stderr);
        exit(2);
      }
      return argv[++i];
    };
    if (arg == "--self-test" || arg == "--self-test=verbose") {
      return davedb::run_self_test(arg.ends_with("=verbose"));
    } else if (arg == "--self-test-child") {
      return davedb::self_test_child();
    } else if (arg == "-h" || arg == "--help") {
      usage(stdout);
      return 0;
    } else if (arg == "-v" || arg == "--version") {
      std::println("davedb {}", kVersion);
      return 0;
    } else if (arg == "-n") {
      read_rc = false;
    } else if (arg == "--batch" || arg == "-batch") {
      batch = true;
    } else if (arg == "-c") {
      for (char ch : std::string_view(value())) {
        script.push_back(ch == ';' ? '\n' : ch);
      }
      script.push_back('\n');
    } else if (arg == "-x") {
      std::string path = value();
      bool ok = false;
      script += read_file(path, &ok);
      script.push_back('\n');
      if (!ok) {
        std::println(stderr, "davedb: cannot read {}", path);
        return 2;
      }
    } else if (arg == "-p") {
      attach_pid = atoi(value());
      if (attach_pid <= 0) {
        std::println(stderr, "davedb: -p needs a process id");
        return 2;
      }
    } else if (arg == "--") {
      i++;
      break;
    } else if (arg.starts_with("-") && arg.size() > 1) {
      std::println(stderr, "davedb: unknown option {}", arg);
      usage(stderr);
      return 2;
    } else {
      break;
    }
  }
  if (i < argc) {
    program = argv[i++];
  }
  for (; i < argc; i++) {
    if (!program_args.empty()) {
      program_args.push_back(' ');
    }
    // Quote, so "run" splits the arguments back as they were given.
    program_args.push_back('\'');
    program_args += argv[i];
    program_args.push_back('\'');
  }

  davedb::install_interrupt_handler();
  davedb::Terminal term(0, 1);
  davedb::Output out(term);
  davedb::Settings settings;
  davedb::Debugger dbg(settings, out);
  davedb::Interpreter shell(dbg, out, term, settings);

  if (term.interactive() && !batch) {
    out.println("davedb {} -- \"help\" lists the commands", kVersion);
  }
  int status = 0;
  if (!program.empty()) {
    if (auto ok = dbg.load_program(program); !ok) {
      out.println("davedb: {}", ok.error().message);
      status = 1;
    } else if (term.interactive() && !batch) {
      out.println("Reading symbols from {}...{}", dbg.program_path(),
                  dbg.image().has_debug_info()
                      ? ""
                      : " (no debugging information)");
    }
  }
  if (!program_args.empty()) {
    std::string_view rest;
    if (auto spec = davedb::Settings::find("args", &rest)) {
      (void)settings.set(**spec, program_args);
    }
  }
  if (attach_pid != 0) {
    if (auto ok = dbg.attach(attach_pid); !ok) {
      out.println("davedb: {}", ok.error().message);
      status = 1;
    }
  }

  shell.load_history();
  // Queued last-first: each queue() goes in front of what is waiting.
  if (!script.empty()) {
    shell.queue(script);
  }
  if (read_rc) {
    const char* home = getenv("HOME");
    std::string rc = std::string(home != nullptr ? home : "") + "/.davedbrc";
    if (access(rc.c_str(), R_OK) == 0) {
      (void)shell.source(rc);
    }
  }
  shell.set_batch(batch);
  int result = shell.run();
  shell.save_history();
  return result != 0 ? result : (batch ? status : 0);
}
