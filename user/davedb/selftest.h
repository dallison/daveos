// SPDX-License-Identifier: Apache-2.0

#pragma once

namespace davedb {

// Checks the debugger end to end. Prints "davedb: self-test ok" and
// returns 0, or says what failed and returns 1.
int run_self_test(bool verbose = false);
// The program the self-test debugs: "davedb --self-test-child".
int self_test_child();

}  // namespace davedb
