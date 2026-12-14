// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --fuzzing --maglev

const re = /a/;

function exec(s) {
  return re.exec(s);
}

%PrepareFunctionForOptimization(exec);
assertEquals(["a"], exec("a"));
%OptimizeMaglevOnNextCall(exec);
assertEquals(["a"], exec("a"));

// Not exposed to fuzzers; without --fuzzing this would fail a debug check in
// RegExpPrototypeExecFast.
%SetForceSlowPath(true);
assertEquals(["a"], exec("a"));
