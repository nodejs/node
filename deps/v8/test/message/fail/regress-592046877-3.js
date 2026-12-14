// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle --allow-natives-syntax

// Regression test for b/592046877: TurboFan and Maglev inline
// GeneratorPrototypeNext into direct calls to ResumeGeneratorTrampoline,
// bypassing the builtin's prologue interrupt check. If execution is
// terminated before SwitchOnGeneratorState runs, the generator remains
// suspended with input_ overwritten by the resume value.
// Inspecting the suspended generator's scopes exercises
// JSGeneratorObject::source_position() -> code_offset().

// JS_BUNDLE_MODULE_ENTRYPOINT:setup.mjs
export function* gen() {
  let outer = 1;
  {
    let inner = 42;
    yield outer + inner;
  }
  yield outer;
}

function noop() {}

export function callNextTF(g, v, cb) {
  cb();
  return g.next(v);
}

export function callNextMaglev(g, v, cb) {
  cb();
  return g.next(v);
}

for (const fn of [callNextTF, callNextMaglev]) {
  %PrepareFunctionForOptimization(fn);
  const tmp = gen();
  fn(tmp, 0, noop);
  fn(tmp, 0, () => {});
}

export const gTF = gen();
gTF.next();
export const gMaglev = gen();
gMaglev.next();
export const payload = {not_a_smi: 1};

// JS_BUNDLE_MODULE_ENTRYPOINT:abort_tf.mjs
import {gTF, payload, callNextTF} from './setup.mjs';
%OptimizeFunctionOnNextCall(callNextTF);
callNextTF(gTF, payload, d8.terminate);

// JS_BUNDLE_MODULE_ENTRYPOINT:absorb1.mjs

// JS_BUNDLE_MODULE_ENTRYPOINT:abort_maglev.mjs
import {gMaglev, payload, callNextMaglev} from './setup.mjs';
if (%IsMaglevEnabled()) %OptimizeMaglevOnNextCall(callNextMaglev);
callNextMaglev(gMaglev, payload, d8.terminate);

// JS_BUNDLE_MODULE_ENTRYPOINT:absorb2.mjs

// JS_BUNDLE_MODULE_ENTRYPOINT:check.mjs
import {gTF, gMaglev} from './setup.mjs';
for (const [label, g] of [['tf', gTF], ['maglev', gMaglev]]) {
  const count = %GetGeneratorScopeCount(g);
  const blockScope = %GetGeneratorScopeDetails(g, 0);
  print(label, 'scopes:', count, 'inner:', blockScope[1].inner);
}
