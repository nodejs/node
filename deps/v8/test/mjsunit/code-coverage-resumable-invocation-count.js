// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-stress-flush-code
// Flags: --no-stress-incremental-marking

// Resuming a generator or async function does not count as an invocation,
// neither in Ignition nor in Sparkplug.

%DebugTogglePreciseCoverage(true);

const source = `
function* gen(n) {
  for (let i = 0; i < n; i++) yield i;
}
async function asyncFn(n) {
  for (let i = 0; i < n; i++) await i;
}
async function* asyncGen(n) {
  for (let i = 0; i < n; i++) {
    await i;
    yield i;
  }
}
function plain() {}
`;
eval(source);

// Reading precise count coverage also resets the counts.
function collectCounts() {
  const counts = {};
  for (const script of %DebugCollectCoverage()) {
    if (script.script !== source) continue;
    for (const {start, end, count} of script) {
      const match =
          /^(?:async )?function\*? ?(\w+)/.exec(source.substring(start, end));
      if (match) counts[match[1]] = count;
    }
  }
  return counts;
}

function runAll(activations, resumes) {
  for (let a = 0; a < activations; a++) {
    for (const x of gen(resumes)) {}
    asyncFn(resumes);
    (async () => {
      for await (const x of asyncGen(resumes)) {}
    })();
    plain();
  }
  %PerformMicrotaskCheckpoint();
}

const expected = {gen: 3, asyncFn: 3, asyncGen: 3, plain: 3};
collectCounts();
runAll(3, 20);
assertEquals(expected, collectCounts());

if (%IsSparkplugEnabled()) {
  %CompileBaseline(gen);
  %CompileBaseline(asyncFn);
  %CompileBaseline(asyncGen);
  runAll(3, 20);
  assertEquals(expected, collectCounts());
}

// Resuming a generator whose count was reset after it started does not drop
// the count below one.
const it = gen(1000);
it.next();
collectCounts();
for (let i = 0; i < 100; i++) it.next();
assertEquals(1, collectCounts().gen);
