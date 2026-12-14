// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_TYPING_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_TYPING_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

// Offline checks for the WebAssembly typing analysis, cache, body check,
// canonicalizer reset and concurrent use. Must run before checks that compile
// a WebAssembly module through the public API (`NativeModuleCount() == 0`).
void RunWasmTypingChecks(Checker* checker);

// Offline check that a live native module stops a canonicalizer reset and
// causes a clean refusal instead of an abort. Runs after `RunSelectionChecks`.
void RunWasmTypingBlockedResetCheck(Checker* checker);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_TYPING_H_
