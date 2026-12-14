// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_JS_DRIVE_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_JS_DRIVE_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

class ScriptRunner;

// Offline and d8 selftests for the `WasmJsDrive` mutator.
void RunWasmJsDriveChecks(Checker* checker);
void RunWasmJsDriveExecutionChecks(Checker* checker, ScriptRunner* runner);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_JS_DRIVE_H_
