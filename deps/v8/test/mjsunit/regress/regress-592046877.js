// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Test that deriving generator bytecode offset from SwitchOnGeneratorState
// works with wide jump table operands (>255 suspend points).

async function thrower() {
  await 0;
  throw new Error('boom');
}

const lines = ['async function wideAsync() {'];
for (let i = 0; i < 300; i++) {
  lines.push('  await 0;');
}
lines.push('  await thrower();');  // line 302 (1-based)
lines.push('}');
eval(lines.join('\n'));

async function testWideAsyncStackTrace() {
  try {
    await wideAsync();
    assertUnreachable();
  } catch (e) {
    assertTrue(e.stack.includes('async wideAsync'));
    assertTrue(e.stack.includes(':302:'));
  }
}

assertPromiseResult(testWideAsyncStackTrace());
