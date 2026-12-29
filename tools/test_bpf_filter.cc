// Standalone DaveCC host test, from the DaveOS root:
// ../c_compiler/bazel-bin/davecc -O2 -c ../c_compiler/bpf_interpreter/bpf_core.c -o /tmp/filter_core.o
// ../c_compiler/bazel-bin/davecc -O2 -std=c++26 -fno-exceptions -Ikernel/abi -Ikernel/bpf
//   -I../c_compiler/bpf_interpreter kernel/bpf/filter.cc tools/test_bpf_filter.cc
//   /tmp/filter_core.o -o /tmp/filter_test && /tmp/filter_test
#include "filter.h"

#include <cassert>

using Seccomp::Filter;
using Seccomp::Instruction;

// Linux sock_filter opcode numbers, independent of the translator's constants.
constexpr Instruction ret_a{0x16, 0, 0, 0};
constexpr Instruction ret_k{0x06, 0, 0, 0x80000000};
constexpr Instruction op(uint16_t code, uint32_t k = 0) {
  return {code, 0, 0, k};
}

uint32_t data[16];

template <size_t N>
void expect(const Instruction (&program)[N], uint32_t expected) {
  Filter filter;
  assert(filter.compile(program, N));
  uint32_t result = ~expected;
  assert(filter.run(data, &result));
  assert(result == expected);
}

template <size_t N>
void reject(const Instruction (&program)[N]) {
  Filter filter;
  KStatus status = filter.compile(program, N);
  assert(!status && status.error() == KError::Inval);
  uint32_t result;
  assert(!filter.run(data, &result));
}

int main() {
  // AArch64 AUDIT_ARCH, low/high halves of args[5], and a two-way jump
  // spanning an expanded DIV X. Reuse after releasing the input.
  Filter filter;
  assert(!filter.compile(nullptr, 1));
  assert(!filter.compile(&ret_k, 0));
  assert(!filter.compile(&ret_k, 4097));
  {
    Instruction program[] = {
        op(0x20, 4), {0x15, 1, 3, 0xc00000b7}, op(0x3c),
        op(0x20, 60), ret_a, op(0x20, 56), ret_a,
    };
    assert(filter.compile(program, 7));
    program[3] = ret_k;
    assert(!filter.compile(program, 7));
  }
  data[1] = 0xc00000b7;
  data[14] = 0x76543210;
  data[15] = 0xfedcba98;
  uint32_t result;
  assert(!filter.run(nullptr, &result));
  assert(!filter.run(data, nullptr));
  assert(filter.run(data, &result) && result == 0xfedcba98);
  data[1] = 0;
  assert(filter.run(data, &result) && result == 0x76543210);

  expect({ret_k}, 0x80000000);
  expect({op(0x0c), ret_a}, 0);  // Both A and X start at zero.
  expect({op(0x80), op(0x81), op(0x0c), ret_a}, 128);
  expect({op(0x00, 0xffffffff), op(0x04, 2), ret_a}, 1);
  expect({op(0x00, 0x80000000), op(0x84), ret_a}, 0x80000000);
  expect({op(0x00, 0xffffffff), op(0x34, 0x80000000), ret_a}, 1);
  expect({op(0x00, 9), op(0x01, 2), op(0x3c), op(0x04, 1), ret_a}, 5);
  expect({op(0x00, 9), op(0x3c), ret_k}, 0);  // DIV X, X=0 exits immediately.
  expect({op(0x00, 1), op(0x01, 63), op(0x6c), ret_a}, 0x80000000);
  expect({op(0x00, 0x80000000), op(0x01, 33), op(0x7c), ret_a}, 0x40000000);
  expect({op(0x00, 0xffffffff), {0x25, 1, 0, 0x80000000}, ret_k, ret_a},
         0xffffffff);
  expect({op(0x00, 7), op(0x07), op(0x00, 2), {0x4d, 0, 1, 0}, op(0x87), ret_a}, 7);
  expect({op(0x00, 7), op(0x02, 15), op(0x01, 3), op(0x03, 0),
          op(0x60, 0), op(0x61, 15), op(0x2c), ret_a}, 21);
  expect({op(0x00, 7), {0x15, 0, 2, 7}, op(0x02, 5), op(0x05, 1),
          op(0x03, 5), op(0x60, 5), ret_a}, 7);

  reject({op(0x00)});  // No terminal RET.
  reject({op(0x120), ret_a});  // High opcode bits must not be truncated.
  reject({op(0x28), ret_a});  // Halfword absolute load.
  reject({op(0x94, 2), ret_a});  // MOD is not in Linux seccomp's whitelist.
  reject({op(0x20, 2), ret_a});
  reject({op(0x20, 64), ret_a});
  reject({op(0x20, 0xfffffffc), ret_a});
  reject({op(0x02, 16), ret_a});
  reject({op(0x61, 0), ret_a});
  reject({ret_a, op(0x60, 0), ret_a});
  reject({{0x15, 1, 0, 0}, op(0x02, 3), op(0x60, 3), ret_a});
  reject({op(0x34), ret_a});
  reject({op(0x64, 32), ret_a});
  reject({op(0x74, 0xffffffff), ret_a});
  reject({op(0x05, 0xffffffff), ret_a});
  reject({{0x1d, 0, 1, 0}, ret_a});
  reject({{0x35, 1, 0, 0}, ret_a});

  // The largest classic jump still fits off16 after maximal intervening growth.
  static Instruction large[4096];
  large[0] = op(0x05, 4094);
  for (unsigned i = 1; i < 4095; ++i) large[i] = op(0x3c);
  large[4095] = ret_k;
  expect(large, 0x80000000);
}
