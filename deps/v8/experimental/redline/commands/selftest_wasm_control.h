// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Offline selftests for WebAssembly control flow, reference branches, calls,
// exceptions and span wrapping in synthesis and `WasmInsert`.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_CONTROL_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_CONTROL_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

class ScriptRunner;

void RunWasmControlChecks(Checker* checker);
void RunWasmControlExecutionChecks(Checker* checker, ScriptRunner* runner);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_CONTROL_H_
