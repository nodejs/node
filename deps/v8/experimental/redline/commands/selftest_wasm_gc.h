// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_GC_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_GC_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

// Offline checks for Wasm GC module types and GC synthesis in `wasm/synth`.
void RunWasmGcChecks(Checker* checker);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_GC_H_
