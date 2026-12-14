// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const numProps = 128;
const props = ['a0: (yield, x)'];
for (let i = 1; i < numProps; i++) {
  props.push(`a${i}: x`);
}
const makeGen = new Function(
    'x', `return (function*() { return { ${props.join(', ')} }; })();`);

// Warm up so the object literal boilerplate has Double fields backed by
// UninitializedHeapNumber boxes and DefineNamedOwnPropertyInLiteral ICs are
// initialized.
for (let i = 0; i < 10; i++) {
  const g = makeGen(1.5 + i);
  g.next();
  const res = g.next().value;
  assertEquals(1.5 + i, res.a0);
  assertEquals(1.5 + i, res.a127);
}

const N = 256;

function runRound(remaining_rounds) {
  if (remaining_rounds === 0) return;

  const ring = new Array(N);
  for (let i = 0; i < N; i++) {
    const g = makeGen(1.5 + i);
    // Suspend right after CreateObjectLiteral, while all 128 double fields
    // still hold UninitializedHeapNumber boxes.
    g.next();
    ring[i] = g;
  }

  // Enqueue an eager memory-measurement GC task, then yield to the event loop
  // so concurrent marking visits the UninitializedHeapNumbers while the
  // callback transitions them in-place to HeapNumbers on the main thread.
  this.performance.measureMemory();
  setTimeout(() => {
    for (let i = 0; i < N; i++) {
      ring[i].next();
    }
    runRound(remaining_rounds - 1);
  });
}

runRound(10);
