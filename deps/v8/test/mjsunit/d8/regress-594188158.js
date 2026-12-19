// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --predictable

// In --predictable mode, requestAnimationFrame must use the same deterministic
// clock as performance.now() instead of leaking real wall-clock time.
const before = performance.now();
let called = false;
requestAnimationFrame(timestamp => {
  called = true;
  const after = performance.now();
  assertEquals('number', typeof timestamp);
  assertTrue(before < timestamp && timestamp < after);
});
setTimeout(() => assertTrue(called));
