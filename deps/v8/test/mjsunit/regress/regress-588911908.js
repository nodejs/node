// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

globalThis.tlaDirectEntered = false;
globalThis.tlaParentEntered = false;
globalThis.sink = function() {};
%NeverOptimizeFunction(globalThis.sink);

const args = new Array(24000).fill('0').join(',');
const throwerUrl = 'data:text/javascript,throw new Error();';
const tlaDirectUrl =
    `data:text/javascript,globalThis.tlaDirectEntered = true;` +
    `globalThis.sink(${args});await 0;`;
const linkerUrl =
    `data:text/javascript,import "${throwerUrl}";import "${tlaDirectUrl}";`;

const depUrl = 'data:text/javascript,' +
    'await new Promise(r => { globalThis.resolveDep = r; });';
const tlaParentUrl = `data:text/javascript,import "${depUrl}";` +
    `globalThis.tlaParentEntered = true;globalThis.sink(${args});await 0;`;

// Pre-link tlaDirectUrl without evaluating it (throwerUrl aborts first).
import(linkerUrl).catch(() => {});
%PerformMicrotaskCheckpoint();
%PerformMicrotaskCheckpoint();

const params = Array.from({length: 1000}, (_, i) => `p${i}`).join(',');
const runNearStackLimit = eval(`(function() {
  let unwound = 0;
  function recurse(${params}) {
    try {
      return recurse();
    } catch (e) {
      if (++unwound === 15) {
        %PerformMicrotaskCheckpoint();
      } else {
        throw e;
      }
    }
  }
  %NeverOptimizeFunction(recurse);
  try {
    recurse();
  } catch {}
})`);
%NeverOptimizeFunction(runNearStackLimit);

// 1. SourceTextModule::Evaluate -> InnerModuleEvaluation -> ExecuteAsyncModule.
let directError;
import(tlaDirectUrl).then(() => assertUnreachable(), (e) => {
  directError = e;
});
runNearStackLimit();
%PerformMicrotaskCheckpoint();
assertFalse(globalThis.tlaDirectEntered);
assertInstanceof(directError, RangeError);

let directReimportError;
import(tlaDirectUrl).then(() => assertUnreachable(), (e) => {
  directReimportError = e;
});
%PerformMicrotaskCheckpoint();
assertSame(directError, directReimportError);

// 2. AsyncModuleExecutionFulfilled -> ExecuteAsyncModule.
let parentError;
import(tlaParentUrl).then(() => assertUnreachable(), (e) => {
  parentError = e;
});
%PerformMicrotaskCheckpoint();
%PerformMicrotaskCheckpoint();

globalThis.resolveDep();
runNearStackLimit();
%PerformMicrotaskCheckpoint();
assertFalse(globalThis.tlaParentEntered);
assertInstanceof(parentError, RangeError);

let parentReimportError;
import(tlaParentUrl).then(() => assertUnreachable(), (e) => {
  parentReimportError = e;
});
%PerformMicrotaskCheckpoint();
assertSame(parentError, parentReimportError);
