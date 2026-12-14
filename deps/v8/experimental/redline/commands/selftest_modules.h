// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Offline and d8 execution selftests for ES module and `--bundle` support.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_MODULES_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_MODULES_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

struct TargetOptions;

void RunModulesOfflineChecks(Checker* checker);
void RunModulesExecutionChecks(Checker* checker, const TargetOptions& target);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_MODULES_H_
