// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-externalize-string --fuzzing
// Flags: --trace-turbo-scheduler

const s = createUncachedExternalString("hello world!");

function foo(a) {
  return a + s;
}

%PrepareFunctionForOptimization(foo);
foo("x");
%OptimizeFunctionOnNextCall(foo, "concurrent");
foo("x");
%WaitForBackgroundOptimization();
