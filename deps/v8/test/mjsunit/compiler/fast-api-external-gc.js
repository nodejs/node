// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --turbo-fast-api-calls --expose-fast-api --allow-natives-syntax
// Flags: --expose-gc
// Flags: --turbofan --no-turbolev --no-optimize-on-next-call-optimizes-to-maglev
// Flags: --deopt-every-n-times=0

// TODO: Drop --no-turbolev and --no-optimize-on-next-call-optimizes-to-maglev
// once Maglev supports fast API calls.

// InitializeFastApiExternalObjectValue must select the external pointer table
// space from the wrapper's actual page. In single-generation builds even a
// kYoung allocation lands in old space.

const fast_c_api = new d8.test.FastCAPI();

function get_pointer() {
  return fast_c_api.get_pointer();
}

function pass_pointer(p) {
  return fast_c_api.pass_pointer(p);
}

function compare_pointers(a, b) {
  return fast_c_api.compare_pointers(a, b);
}

function assert_is_external(p) {
  return fast_c_api.assert_is_external(p);
}

const kept = [];

function allocate_batch(n) {
  for (let i = 0; i < n; i++) {
    const ext = get_pointer();
    const passed = pass_pointer(ext);
    if ((i & 7) === 0) {
      kept.push(ext, passed);
    }
  }
}

function verify_kept() {
  for (let i = 0; i < kept.length; i += 2) {
    assert_is_external(kept[i]);
    assert_is_external(kept[i + 1]);
    assertTrue(compare_pointers(kept[0], kept[i]));
    assertTrue(compare_pointers(kept[i], kept[i + 1]));
  }
}

%PrepareFunctionForOptimization(get_pointer);
%PrepareFunctionForOptimization(pass_pointer);
%PrepareFunctionForOptimization(compare_pointers);
%PrepareFunctionForOptimization(allocate_batch);

allocate_batch(64);
gc({type: 'minor'});
verify_kept();

fast_c_api.reset_counts();
%OptimizeFunctionOnNextCall(get_pointer);
%OptimizeFunctionOnNextCall(pass_pointer);
%OptimizeFunctionOnNextCall(compare_pointers);
%OptimizeFunctionOnNextCall(allocate_batch);

const batch_size = 512;
allocate_batch(batch_size);
assertEquals(2 * batch_size, fast_c_api.fast_call_count());
assertEquals(0, fast_c_api.slow_call_count());
gc({type: 'minor'});
verify_kept();
gc();
verify_kept();
