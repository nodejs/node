// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const get = function() {
  'use strict';
  return !this.at(-134217728);
};
Object.defineProperty(Array.prototype, 'boom', {get});

function probe(receiver) {
  return receiver.boom;
}

function sloppy(y) {
  arguments.length = 134217728;
  return probe(y === 2 ? null : arguments);
}

function hidden() {
  'use strict';
  if (this) {
    const z = sloppy(1);
    if (z) return 4;
  }
  return 5;
}
Object.defineProperty(Boolean.prototype, 'secret', {get: hidden});

function victim(flag, y) {
  if (flag) {
    y = y | 0;
    return ((y >>> 2 >>> 3) !== (y >>> 5)).secret;
  }
}

%PrepareFunctionForOptimization(get);
%PrepareFunctionForOptimization(probe);
%PrepareFunctionForOptimization(sloppy);
%PrepareFunctionForOptimization(hidden);
%PrepareFunctionForOptimization(victim);

const array = [1, , {}];
probe(array);
probe(array);
true.secret;
true.secret;
victim(true, 1);
victim(true, 1);

%OptimizeFunctionOnNextCall(victim);
assertEquals(undefined, victim(false, 1));
assertEquals(5, victim(true, 1));
