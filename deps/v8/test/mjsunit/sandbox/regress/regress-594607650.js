// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc --allow-natives-syntax
// Flags: --no-turbolev --no-optimize-on-next-call-optimizes-to-maglev
// Flags: --concurrent-recompilation

(function TestLookupSpecialFieldAccessorCorruptedName() {
  if (!%IsConcurrentRecompilationSupported() || !%IsTurbofanEnabled()) return;

  function setCons(obj, map, len, first, second) {
    Sandbox.corruptObjectField(obj, 'map', map);
    Sandbox.corruptObjectField(obj, 'raw_hash_field', 3);
    Sandbox.corruptObjectField(obj, 'length', len);
    Sandbox.corruptObjectField(obj, 'first', first | 1);
    Sandbox.corruptObjectField(obj, 'second', second | 1);
  }

  const key0 = 'prop_name_0_pad';
  const key1 = 'prop_name_1_pad';
  function target(a) {
    return a.prop_name_0_pad + a.prop_name_1_pad;
  }

  // Fibonacci ConsString DAG so background SlowFlatten on key1 spans a
  // main-thread HandleScope extension free cycle during JSON.stringify.
  let s1 = 'abcdefghijklm', s2 = 'nopqrstuvwxyz', empty2 = 'empty_leaf_pad';
  const dag = Array.from({length: 30}, () => s1 + s2);

  let unflattened = 0;
  const sparse = [];
  sparse[100000] = 1;
  sparse.length = 3500;
  sparse[2500] = {
    toJSON() {
      %Resume('TurbofanInlining');
      for (let s = 0;
           s < 50000 && Sandbox.readObjectField(key0, 'second') === unflattened;
           s++) {
      }
      return 1;
    }
  };

  %PrepareFunctionForOptimization(target);
  for (let i = 0; i < 5; i++) target([1, 2, 3]);
  %WaitForBackgroundOptimization();
  gc();

  const consMap = Sandbox.readObjectField(dag[0], 'map');
  const e1 = Sandbox.getAddressOf(''), e2 = Sandbox.getAddressOf(empty2);
  const abc = Sandbox.getAddressOf('abc'), def = Sandbox.getAddressOf('def');
  unflattened = (def | 1) >>> 0;

  Sandbox.corruptObjectField(empty2, 'length', 0);
  for (let i = 0; i < dag.length - 1; i++) {
    const l = i === 0 ? e1 : Sandbox.getAddressOf(dag[i - 1]);
    const r = i === 0 ? e2 : (i === 1 ? e1 : Sandbox.getAddressOf(dag[i - 2]));
    setCons(dag[i], consMap, 0, l, r);
  }
  const slow = Sandbox.getAddressOf(dag[dag.length - 1]);
  setCons(
      dag[dag.length - 1], consMap, 3, abc,
      Sandbox.getAddressOf(dag[dag.length - 2]));

  %BlockAt('TurbofanInlining', 10000);
  %OptimizeFunctionOnNextCall(target, 'concurrent');
  target([1, 2, 3]);
  assertTrue(%WaitUntilBlocked('TurbofanInlining', 10000));

  setCons(key0, consMap, 6, abc, def);
  setCons(key1, consMap, 6, slow, def);
  JSON.stringify(sparse);
  %WaitForBackgroundOptimization();
})();
