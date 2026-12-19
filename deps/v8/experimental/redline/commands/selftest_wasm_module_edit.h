// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Offline selftests for append-only WebAssembly module editing
// (`wasm/module_edit.h` and `WasmModuleEdit`).

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_MODULE_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_MODULE_EDIT_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

void RunWasmModuleEditChecks(Checker* checker);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_MODULE_EDIT_H_
