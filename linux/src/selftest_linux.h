// Volundex - Linux selftest entry point
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>

namespace volundex {
// Runs the Linux self-test suite: shared modules (tree, query, runsettings,
// targets) and the POSIX walker on a scratch directory under /tmp. Appends
// PASS/FAIL lines to `out` and returns true only when every check passed.
bool linux_selftest(std::string& out);
// The self-test suites of the shared sources plus the Linux regression checks,
// which run the program itself. Takes a few seconds; `volundex selftest` runs it,
// `volundex doctor` does not.
bool linux_regression_selftest(std::string& out);
} // namespace volundex
