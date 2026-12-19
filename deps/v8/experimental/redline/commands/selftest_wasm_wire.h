// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Offline selftests for Wasm wire builders, section edits, values, and
// opcodes.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_WIRE_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_WIRE_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

void RunWasmWireChecks(Checker* checker);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_WIRE_H_
