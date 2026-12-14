// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// A long property chain is parsed iteratively but the source range visitor
// that runs after parsing when block coverage is enabled walks it
// recursively. Running out of stack there must throw a RangeError instead of
// hitting the visitor's "Unhandled stack overflow" check.

%DebugToggleBlockCoverage(true);

const chain = 'o' + '.p'.repeat(200000);
var o = {};

// Top-level code (Parser::ParseProgram).
assertThrows(() => eval(chain), RangeError);

// Lazily compiled function (Parser::ParseFunction). The preparser does not
// build an AST, so the visitor only runs when the function is compiled.
const f = eval(`function g() { return ${chain}; }; g`);
assertThrows(f, RangeError);
