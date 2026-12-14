// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SELF_DIFF_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SELF_DIFF_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

class ScriptRunner;
struct TargetOptions;

// Offline selftests for `SelfDiff`.
void RunSelfDiffChecks(Checker* checker);
// Checks the `SelfDiff` harness in d8: differences that a test hook makes,
// and pure functions that must give no difference. The second check starts
// targets with the d8 flags of the Maglev and Turbolev presets.
void RunSelfDiffExecutionChecks(Checker* checker, ScriptRunner* runner);
// Live d8 checks for the `redline selfdiff` command.
void RunSelfDiffCommandChecks(Checker* checker, const TargetOptions& target);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SELF_DIFF_H_
