// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Offline and d8 selftests for WebAssembly compile-time builtin call
// analysis and synthesis.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_BUILTINS_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_BUILTINS_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

class ScriptRunner;

void RunWasmBuiltinsChecks(Checker* checker);
void RunWasmBuiltinsExecutionChecks(Checker* checker, ScriptRunner* runner);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_BUILTINS_H_
