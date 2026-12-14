// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_V8_WASM_GEN_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_V8_WASM_GEN_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

class ScriptRunner;

// Offline and d8 checks for `V8WasmModule` and `wasm/v8_random_module.h`.
// Offline checks run before `RunSelectionChecks`, while
// `NativeModuleCount() == 0`.
void RunV8WasmGenChecks(Checker* checker);
void RunV8WasmGenExecutionChecks(Checker* checker, ScriptRunner* runner);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_V8_WASM_GEN_H_
