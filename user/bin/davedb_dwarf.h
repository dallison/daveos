// SPDX-License-Identifier: Apache-2.0
// DWARF 4 reader for DaveCC objects and executables.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum DbLoc {
  kDbNone = 0,
  kDbReg = 1,
  kDbFbreg = 2,
  kDbAddr = 3,
  kDbBreg = 4,
};

struct DbSym {
  std::string name;
  uint64_t value = 0;
  uint64_t size = 0;
  bool func = false;
};

struct DbFunc {
  std::string name;
  uint64_t lo = 0;
  uint64_t hi = 0;
};

struct DbLine {
  uint64_t addr = 0;
  int line = 0;
  std::string file;
};

struct DbVar {
  std::string name;
  uint64_t lo = 0;
  uint64_t hi = 0;
  int kind = kDbNone;
  int reg = 0;
  int64_t offset = 0;
};

struct DbImage {
  std::vector<DbSym> syms;
  std::vector<DbFunc> funcs;
  std::vector<DbLine> lines;
  std::vector<DbVar> vars;
  uint64_t load_vaddr = 0;
  bool is_dyn = false;
  std::string error;
};

bool db_load_image(const char* path, DbImage* out);

const DbSym* db_find_sym(const DbImage& img, const char* name);
const DbFunc* db_func_at(const DbImage& img, uint64_t file_addr);
const DbLine* db_line_at(const DbImage& img, uint64_t file_addr);
const DbSym* db_sym_at(const DbImage& img, uint64_t file_addr);
const DbVar* db_var_at(const DbImage& img, const char* name, uint64_t file_addr);
std::string db_name_at(const DbImage& img, uint64_t file_addr);
