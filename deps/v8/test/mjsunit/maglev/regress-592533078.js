// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function getHeapNumber(n) {
  const o = { d: 1.5 };
  o.d = n;
  return Object.getOwnPropertyDescriptor(o, 'd').value;
}

function thrower() {
  throw 1;
}
%NeverOptimizeFunction(thrower);

const box = { val: {} };
box.val = 'init';
box.val = getHeapNumber(1);

function readValProp(o) {
  return o.val.nonexistent;
}
%PrepareFunctionForOptimization(readValProp);
readValProp(box);
readValProp(box);
%OptimizeFunctionOnNextCall(readValProp);
assertEquals(undefined, readValProp(box));

// Case 1: A live InitialValue(receiver) saved in a local must not be clobbered
// by a catch block's receiver ExceptionPhi.
function clobberInitialReceiver(outer, branch, sub) {
  'use strict';
  const initial = this;
  let sink = 0;

  try {
    // Store initial into a HeapObject field on every throwing path so the
    // catch block elides CheckHeapObject on initial.
    if (outer === 2) {
      box.val = initial;
      thrower();
    }
    // Comparing `this` to internalized string literals updates the interpreter
    // receiver to CheckedInternalizedString, so joins create a separate numeric
    // Phi for `this` that untags and retags with Smi canonicalization.
    if (outer === 0) {
      if (branch) {
        if (sub) {
          if (this === 'a') return 0;
        }
        sink += this + 0.5;
      } else {
        sink += this + 0.5;
      }
      sink += 1;
    } else {
      if (branch) {
        if (sub) {
          if (this === 'b') return 0;
        }
        sink += this + 0.5;
      } else {
        sink += this + 0.5;
      }
      sink += 2;
    }
    sink += this - 0.5;
    box.val = initial;
    thrower();
  } catch (e) {
    box.val = initial;
    return { val: initial, self: this };
  }
  return sink;
}

%PrepareFunctionForOptimization(clobberInitialReceiver);
clobberInitialReceiver.call('a', 0, 1, 1);
clobberInitialReceiver.call('b', 1, 1, 1);
clobberInitialReceiver.call(getHeapNumber(1), 2, 0, 0);
clobberInitialReceiver.call(getHeapNumber(2), 0, 1, 0);
clobberInitialReceiver.call(getHeapNumber(3), 0, 0, 0);
clobberInitialReceiver.call(getHeapNumber(4), 1, 1, 0);
clobberInitialReceiver.call(getHeapNumber(5), 1, 0, 0);

%OptimizeFunctionOnNextCall(clobberInitialReceiver);
const res1 = clobberInitialReceiver.call(getHeapNumber(0x3fffffff), 0, 0, 0);
assertEquals(0x3fffffff, res1.val);
assertEquals(0x3fffffff, res1.self);
assertEquals(undefined, readValProp(box));

// Case 2: A live receiver ExceptionPhi from an earlier catch block must not be
// clobbered by a later catch block's receiver ExceptionPhi.
function clobberPriorCatchReceiver(outer, branch, sub) {
  'use strict';
  let sink = 0;

  try {
    // Force a receiver ExceptionPhi in the first catch block.
    if (outer === -1) {
      if (this === 'z') thrower();
      return 0;
    }
    thrower();
  } catch (e) {
    const saved = this;
    if (outer === -1) return saved;

    try {
      if (outer === 2) {
        box.val = saved;
        thrower();
      }
      if (outer === 0) {
        if (branch) {
          if (sub) {
            if (this === 'a') return 0;
          }
          sink += this + 0.5;
        } else {
          sink += this + 0.5;
        }
        sink += 1;
      } else {
        if (branch) {
          if (sub) {
            if (this === 'b') return 0;
          }
          sink += this + 0.5;
        } else {
          sink += this + 0.5;
        }
        sink += 2;
      }
      sink += this - 0.5;
      box.val = saved;
      thrower();
    } catch (e2) {
      box.val = saved;
      return { val: saved, self: this };
    }
  }
  return sink;
}

%PrepareFunctionForOptimization(clobberPriorCatchReceiver);
clobberPriorCatchReceiver.call('z', -1, 0, 0);
clobberPriorCatchReceiver.call('a', 0, 1, 1);
clobberPriorCatchReceiver.call('b', 1, 1, 1);
clobberPriorCatchReceiver.call(getHeapNumber(1), 2, 0, 0);
clobberPriorCatchReceiver.call(getHeapNumber(2), 0, 1, 0);
clobberPriorCatchReceiver.call(getHeapNumber(3), 0, 0, 0);
clobberPriorCatchReceiver.call(getHeapNumber(4), 1, 1, 0);
clobberPriorCatchReceiver.call(getHeapNumber(5), 1, 0, 0);

%OptimizeFunctionOnNextCall(clobberPriorCatchReceiver);
const res2 = clobberPriorCatchReceiver.call(getHeapNumber(0x3fffffff), 0, 0, 0);
assertEquals(0x3fffffff, res2.val);
assertEquals(0x3fffffff, res2.self);
assertEquals(undefined, readValProp(box));
