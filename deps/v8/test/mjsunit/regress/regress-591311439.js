// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const MB = 1024 * 1024;
const buffers = [];
try {
  buffers.push(new ArrayBuffer(16381 * MB));
} catch (e) {
  // May fail on 32-bit platforms or configurations with a smaller pool.
  assertInstanceof(e, RangeError);
  quit(0);
}
// Use 4 MiB so the backing store exceeds the remaining space in the 16 GiB
// pool under both PAInSandboxAllocator (2 MiB left) and
// DefaultInSandboxAllocator when v8_enable_partition_alloc=false (3 MiB left).
const str = 'a'.repeat(4 * MB);
assertThrows(() => %StringUtf8Value(str), RangeError);
