// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle-reprl --allow-natives-syntax --expose-gc
// Flags: --trace-gc --logfile=- --log-function-events

// JS_BUNDLE_SCRIPT
// Part 1: Schedule a GC interrupt at the end of the script so it is not
// consumed during Part 1 and must be drained in ResetIsolateStateForReprl
// before Part 2 is parsed/compiled.
// CHECK: part 1
// CHECK-NOT: function,parse-script,
// CHECK: Mark-Compact {{.*}} testing;
print("part 1");
%ScheduleGCInStackCheck();

// JS_BUNDLE_SCRIPT
// Part 2: Run a loop with stack checks and verify the scheduled GC from
// Part 1 did not leak into Part 2 (neither at script entry nor in the loop).
// CHECK: function,parse-script,
// CHECK-NOT: Mark-Compact {{.*}} testing;
// CHECK: part 2 end
for (let i = 0; i < 10; i++) {}
print("part 2 end");

// JS_BUNDLE_SCRIPT
// Part 3: Schedule a GC interrupt and abort execution with
// %TerminateExecution(). Shell::ExecuteSource re-requests TERMINATE_EXECUTION,
// leaving both TERMINATE_EXECUTION and API_INTERRUPT pending entering
// ResetIsolateStateForReprl.
// CHECK: part 3
// CHECK-NOT: function,parse-script,
// CHECK: Mark-Compact {{.*}} testing;
print("part 3");
%ScheduleGCInStackCheck();
%TerminateExecution();

// JS_BUNDLE_SCRIPT
// Part 4: Run a loop with stack checks and verify the scheduled GC from
// Part 3 did not leak into Part 4.
// CHECK: function,parse-script,
// CHECK-NOT: Mark-Compact {{.*}} testing;
// CHECK: part 4 end
for (let i = 0; i < 10; i++) {}
print("part 4 end");

// JS_BUNDLE_SCRIPT
// Part 5: Verify %ScheduleBreak() left pending across REPRL reset is drained
// cleanly after the debug delegate is cleared.
// CHECK: part 5
print("part 5");
d8.debugger.enable();
%ScheduleBreak();

// JS_BUNDLE_SCRIPT
// Part 6: Run a loop with stack checks and verify execution completes normally.
// CHECK: part 6
for (let i = 0; i < 10; i++) {}
print("part 6");
