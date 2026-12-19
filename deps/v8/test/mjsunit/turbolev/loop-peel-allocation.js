// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --turbofan --turbolev --turbolev-non-eager-loop-peeling
// Flags: --allow-natives-syntax

// Elided JSArray + nested FixedArray whose VirtualObject slots hold loop
// header phis (`acc` and `i`); live only in an untaken deopt branch so Maglev
// EA elides both allocations and materializes distinct phi values on deopt.
function peel_elided_allocation_with_deopt(n, deopt_at) {
  let acc = 10;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const pair = new Array(acc, i, "tag");
    if (i === deopt_at) {
      %DeoptimizeNow();
      return pair[0] + pair[1];
    }
    acc += i + 1;
  }
  return acc;
}
%PrepareFunctionForOptimization(peel_elided_allocation_with_deopt);
assertEquals(25, peel_elided_allocation_with_deopt(5, -1));
assertEquals(25, peel_elided_allocation_with_deopt(5, -1));
%OptimizeFunctionOnNextCall(peel_elided_allocation_with_deopt);
assertEquals(10, peel_elided_allocation_with_deopt(0, -1));
assertEquals(11, peel_elided_allocation_with_deopt(1, -1));
assertEquals(25, peel_elided_allocation_with_deopt(5, -1));
assertOptimized(peel_elided_allocation_with_deopt);
assertEquals(10, peel_elided_allocation_with_deopt(5, 0));
const peel_elided_loop_deopt =
    copyFunctionWithFreshFeedback(peel_elided_allocation_with_deopt);
%PrepareFunctionForOptimization(peel_elided_loop_deopt);
assertEquals(25, peel_elided_loop_deopt(5, -1));
assertEquals(25, peel_elided_loop_deopt(5, -1));
%OptimizeFunctionOnNextCall(peel_elided_loop_deopt);
assertEquals(19, peel_elided_loop_deopt(5, 3));

// Nested constant boilerplate literal allocates inner object/array Allocations
// stored directly inside outer's VirtualObject slots, exercising nested slot
// remapping and allocations_elide_map propagation in CloneAllocation.
function peel_nested_boilerplate_literal(n, escape_first_only) {
  const out = [];
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const outer = { inner: { value: 1 }, arr: [2, 3] };
    if (!escape_first_only || i === 0) {
      outer.inner.value += i;
      out.push(outer);
    }
  }
  return out;
}
%PrepareFunctionForOptimization(peel_nested_boilerplate_literal);
peel_nested_boilerplate_literal(4, false);
peel_nested_boilerplate_literal(4, true);
%OptimizeFunctionOnNextCall(peel_nested_boilerplate_literal);
const nested_all = peel_nested_boilerplate_literal(3, false);
assertEquals(3, nested_all.length);
assertNotSame(nested_all[0], nested_all[1]);
assertNotSame(nested_all[0].inner, nested_all[1].inner);
assertNotSame(nested_all[0].arr, nested_all[1].arr);
assertEquals([1, 2, 3], nested_all.map(o => o.inner.value));
const nested_first = peel_nested_boilerplate_literal(3, true);
assertEquals(1, nested_first.length);
assertEquals(1, nested_first[0].inner.value);
assertOptimized(peel_nested_boilerplate_literal);

// Pre-loop Allocation (`shared`) stored directly into a cloned VirtualObject
// slot via `new Array(prev, i)`, escaping only on the peeled iteration (i ===
// 0) while `prev` is cleared to `null` on the backedge, makes the cloned
// wrapper the sole escaping consumer of `shared` (via allocations_elide_map).
function peel_loop_invariant_dep(n, seed) {
  const shared = new Array(seed, 1);
  let prev = shared;
  let escaped = null;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const wrapper = new Array(prev, i);
    if (i === 0) {
      escaped = wrapper;
    }
    prev = null;
  }
  return escaped;
}
%PrepareFunctionForOptimization(peel_loop_invariant_dep);
assertEquals([10, 1], peel_loop_invariant_dep(4, 10)[0]);
assertEquals([10, 1], peel_loop_invariant_dep(4, 10)[0]);
%OptimizeFunctionOnNextCall(peel_loop_invariant_dep);
assertSame(null, peel_loop_invariant_dep(0, 10));
const inv_res = peel_loop_invariant_dep(4, 10);
assertEquals([10, 1], inv_res[0]);
assertEquals(0, inv_res[1]);
assertOptimized(peel_loop_invariant_dep);

// Escaping allocation carried through an array and a header phi must allocate
// distinct objects with separate field values across peeled and loop bodies.
function peel_escaping_allocation(n) {
  const out = [];
  let last = null;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const item = { index: i, prev: last };
    out.push(item);
    last = item;
  }
  return { out, last };
}
%PrepareFunctionForOptimization(peel_escaping_allocation);
peel_escaping_allocation(4);
peel_escaping_allocation(4);
%OptimizeFunctionOnNextCall(peel_escaping_allocation);
const esc_res = peel_escaping_allocation(4);
assertEquals(4, esc_res.out.length);
assertSame(esc_res.out[3], esc_res.last);
assertNotSame(esc_res.out[0], esc_res.out[1]);
assertSame(null, esc_res.out[0].prev);
assertSame(esc_res.out[0], esc_res.out[1].prev);
assertEquals([0, 1, 2, 3], esc_res.out.map(o => o.index));
assertOptimized(peel_escaping_allocation);

// Constant-only body Allocation dominating loop exit (no header phi) and live
// solely in an untaken downstream deopt frame (no feedback on `held.x`, so
// Maglev emits an unconditional eager Deopt with zero regular downstream uses)
// exercises DeoptInfoHasValue's raw-frame check rejecting peeling.
function body_const_alloc_in_exit_deopt(n, trigger_deopt) {
  let i = 0;
  let held;
  for (;;) {
    %AssertNotPeeled();
    const empty = {};
    held = empty;
    if (++i >= n) break;
  }
  if (trigger_deopt) {
    return held.x;
  }
  return null;
}
%PrepareFunctionForOptimization(body_const_alloc_in_exit_deopt);
assertSame(null, body_const_alloc_in_exit_deopt(3, false));
assertSame(null, body_const_alloc_in_exit_deopt(3, false));
%OptimizeFunctionOnNextCall(body_const_alloc_in_exit_deopt);
assertSame(null, body_const_alloc_in_exit_deopt(3, false));
assertOptimized(body_const_alloc_in_exit_deopt);
assertSame(undefined, body_const_alloc_in_exit_deopt(3, true));

// Body Allocation dominating loop exit and captured downstream in a new Array
// must prevent peeling.
function body_alloc_in_downstream_vobj(n, trigger_deopt) {
  let i = 0;
  let inner;
  for (;;) {
    %AssertNotPeeled();
    inner = new Array(1, 2);
    if (++i >= n) break;
  }
  const outer = new Array(inner, 0);
  if (trigger_deopt) {
    %DeoptimizeNow();
    return outer[0][0] + outer[0][1];
  }
  return 0;
}
%PrepareFunctionForOptimization(body_alloc_in_downstream_vobj);
assertEquals(0, body_alloc_in_downstream_vobj(3, false));
assertEquals(0, body_alloc_in_downstream_vobj(3, false));
%OptimizeFunctionOnNextCall(body_alloc_in_downstream_vobj);
assertEquals(0, body_alloc_in_downstream_vobj(3, false));
assertOptimized(body_alloc_in_downstream_vobj);
assertEquals(3, body_alloc_in_downstream_vobj(3, true));

// Packed-array for..of loop allocates JSIteratorResult in the body prior to
// escape analysis and should be peeled, including with an in-loop deopt.
function peel_for_of_array(arr, deopt_val) {
  let sum = 0;
  for (const x of arr) {
    %AssertPeeled();
    if (x === deopt_val) {
      %DeoptimizeNow();
    }
    sum += x;
  }
  return sum;
}
const sample = [1, 2, 3, 4, 5];
%PrepareFunctionForOptimization(peel_for_of_array);
assertEquals(15, peel_for_of_array(sample, -1));
assertEquals(15, peel_for_of_array(sample, -1));
%OptimizeFunctionOnNextCall(peel_for_of_array);
assertEquals(0, peel_for_of_array([], -1));
assertEquals(7, peel_for_of_array([7], -1));
assertEquals(15, peel_for_of_array(sample, -1));
assertOptimized(peel_for_of_array);
assertEquals(15, peel_for_of_array(sample, 1));
%OptimizeFunctionOnNextCall(peel_for_of_array);
assertEquals(15, peel_for_of_array(sample, 4));

// Inlined constructor calling an uninlined function marks its fresh receiver
// Allocation forced_escaping() for lazy deopt materialization; both peeled and
// loop iterations must preserve that bit and materialize `this` on lazy deopt.
function maybe_lazy_deopt(step, deopt_at) {
  if (step === deopt_at) {
    %DeoptimizeFunction(peel_forced_escaping_receiver);
  }
  return step + 1;
}
%NeverOptimizeFunction(maybe_lazy_deopt);

function BoxedStep(step, deopt_at) {
  this.before = step;
  this.after = maybe_lazy_deopt(step, deopt_at);
}

function peel_forced_escaping_receiver(n, deopt_at) {
  let total = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const box = new BoxedStep(i, deopt_at);
    total += box.before + box.after;
  }
  return total;
}
%PrepareFunctionForOptimization(BoxedStep);
%PrepareFunctionForOptimization(peel_forced_escaping_receiver);
assertEquals(16, peel_forced_escaping_receiver(4, -1));
assertEquals(16, peel_forced_escaping_receiver(4, -1));
%OptimizeFunctionOnNextCall(peel_forced_escaping_receiver);
assertEquals(16, peel_forced_escaping_receiver(4, -1));
assertOptimized(peel_forced_escaping_receiver);
assertEquals(16, peel_forced_escaping_receiver(4, 0));
%OptimizeFunctionOnNextCall(peel_forced_escaping_receiver);
assertEquals(16, peel_forced_escaping_receiver(4, 2));

// Body and downstream Allocations skipped by RewireDeoptFramePhiRefs: in the
// body, passing `box` as receiver to an inlined helper calling unoptimized
// `touch_box` marks `box` forced_escaping() so TryGetDeoptVirtualObject skips
// it; downstream, `after_no_deopt` is returned directly with no subsequent
// deopt point, while `after_deopt` is rewritten via RewireDeoptFramePhiRefs.
function touch_box() {
  return 0;
}
%NeverOptimizeFunction(touch_box);

function read_first_after_touch() {
  touch_box();
  return this[0];
}

function peel_rewire_vobj_phi(n, trigger_deopt) {
  let acc = 0;
  let sum = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const box = new Array(acc, "body");
    sum += read_first_after_touch.call(box);
    acc = acc + i + 1;
  }
  const after_deopt = new Array(acc, "deopt");
  const after_no_deopt = new Array(acc, "nodeopt");
  acc = 0;
  if (trigger_deopt) {
    %DeoptimizeNow();
    return after_deopt[0] + 99;
  }
  return after_no_deopt;
}
%PrepareFunctionForOptimization(read_first_after_touch);
%PrepareFunctionForOptimization(peel_rewire_vobj_phi);
assertEquals([0, "nodeopt"], peel_rewire_vobj_phi(0, false));
assertEquals([10, "nodeopt"], peel_rewire_vobj_phi(4, false));
assertEquals([10, "nodeopt"], peel_rewire_vobj_phi(4, false));
%OptimizeFunctionOnNextCall(peel_rewire_vobj_phi);
assertEquals([0, "nodeopt"], peel_rewire_vobj_phi(0, false));
assertEquals([10, "nodeopt"], peel_rewire_vobj_phi(4, false));
assertOptimized(peel_rewire_vobj_phi);
assertEquals(99, peel_rewire_vobj_phi(0, true));
const peel_rewire_vobj_phi_nonzero =
    copyFunctionWithFreshFeedback(peel_rewire_vobj_phi);
%PrepareFunctionForOptimization(peel_rewire_vobj_phi_nonzero);
assertEquals([0, "nodeopt"], peel_rewire_vobj_phi_nonzero(0, false));
assertEquals([10, "nodeopt"], peel_rewire_vobj_phi_nonzero(4, false));
assertEquals([10, "nodeopt"], peel_rewire_vobj_phi_nonzero(4, false));
%OptimizeFunctionOnNextCall(peel_rewire_vobj_phi_nonzero);
assertEquals(109, peel_rewire_vobj_phi_nonzero(4, true));

// Elided downstream Allocation (`after_deopt`) allocated before the branch and
// deopted in the branch target as the sole downstream consumer of header phi
// `acc` (non-deopt path returns 0).
function peel_downstream_elided_sole_phi_use(n, trigger_deopt) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const tmp = new Array(i, "s");
    acc = acc + tmp[0] + 1;
  }
  const after_deopt = new Array(acc, "sole");
  acc = 0;
  if (trigger_deopt) {
    %DeoptimizeNow();
    return after_deopt[0] + 50;
  }
  return 0;
}
%PrepareFunctionForOptimization(peel_downstream_elided_sole_phi_use);
assertEquals(0, peel_downstream_elided_sole_phi_use(0, false));
assertEquals(0, peel_downstream_elided_sole_phi_use(4, false));
%OptimizeFunctionOnNextCall(peel_downstream_elided_sole_phi_use);
assertEquals(0, peel_downstream_elided_sole_phi_use(4, false));
assertOptimized(peel_downstream_elided_sole_phi_use);
assertEquals(50, peel_downstream_elided_sole_phi_use(0, true));
const peel_sole_phi_nonzero =
    copyFunctionWithFreshFeedback(peel_downstream_elided_sole_phi_use);
%PrepareFunctionForOptimization(peel_sole_phi_nonzero);
assertEquals(0, peel_sole_phi_nonzero(0, false));
assertEquals(0, peel_sole_phi_nonzero(4, false));
%OptimizeFunctionOnNextCall(peel_sole_phi_nonzero);
assertEquals(60, peel_sole_phi_nonzero(4, true));

// Allocated closure (JSFunction Allocation) inside a peeled loop hits
// specialization_context_data_ copying in CloneAllocation.
function peel_closure_specialization(n, base, out) {
  let sum = 0;
  for (var i = 0; i < n; i++) {
    %AssertPeeled();
    const fn = (x) => base + x;
    sum += fn(i);
    if (i === 0) out[0] = fn;
  }
  return sum;
}
const closure_out = [null];
%PrepareFunctionForOptimization(peel_closure_specialization);
assertEquals(46, peel_closure_specialization(4, 10, closure_out));
assertEquals(46, peel_closure_specialization(4, 10, closure_out));
%OptimizeFunctionOnNextCall(peel_closure_specialization);
assertEquals(0, peel_closure_specialization(0, 10, closure_out));
assertEquals(46, peel_closure_specialization(4, 10, closure_out));
assertEquals(15, closure_out[0](5));
assertOptimized(peel_closure_specialization);

// Sequential peeled loops: loop 2 peels first (leaving cloned elided
// Allocations and Identity nodes downstream), then loop 1's IsCloneable must
// scan loop 2 without force-escaping its Allocations, and loop 1's phi rewrite
// must update both loop 2's peeled and original VirtualObject slots.
function peel_sequential_loops_with_elided_alloc(n, m, deopt_at) {
  let acc = 1;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const tmp = new Array(acc, i, "tmp");
    acc += tmp[1] + 1;
  }
  let sum = 0;
  for (let j = 0; j < m; j++) {
    %AssertPeeled();
    const pair = new Array(acc, j, "seq");
    if (j === deopt_at) {
      %DeoptimizeNow();
      return pair[0] + pair[1];
    }
    sum += acc + j;
  }
  return sum;
}
%PrepareFunctionForOptimization(peel_sequential_loops_with_elided_alloc);
assertEquals(34, peel_sequential_loops_with_elided_alloc(3, 4, -1));
assertEquals(34, peel_sequential_loops_with_elided_alloc(3, 4, -1));
%OptimizeFunctionOnNextCall(peel_sequential_loops_with_elided_alloc);
assertEquals(34, peel_sequential_loops_with_elided_alloc(3, 4, -1));
assertOptimized(peel_sequential_loops_with_elided_alloc);
assertEquals(7, peel_sequential_loops_with_elided_alloc(3, 4, 0));
const peel_seq_loop_deopt =
    copyFunctionWithFreshFeedback(peel_sequential_loops_with_elided_alloc);
%PrepareFunctionForOptimization(peel_seq_loop_deopt);
assertEquals(34, peel_seq_loop_deopt(3, 4, -1));
assertEquals(34, peel_seq_loop_deopt(3, 4, -1));
%OptimizeFunctionOnNextCall(peel_seq_loop_deopt);
assertEquals(9, peel_seq_loop_deopt(3, 4, 2));

// Non-eagerly inlined helper pushes its loop onto peelable_loops after the
// caller's loop, so the helper loop peels first (leaving an Identity to its
// PEM phi). Threading the result through a header phi (`carried`) of the
// caller's loop keeps the forward edge pointing at that Identity, exercising
// CloneAllocation's post-Lookup UnwrapAliases() on a replaced header phi.
function inlined_first_loop(n, seed) {
  let acc = seed;
  let extra = 1;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const step = new Array(acc, i, "h");
    acc += step[1] + extra;
    extra = (extra & 1) ? 1 : 2;
  }
  return acc;
}

function peel_inlined_loop_then_second_loop(n, m, deopt_at) {
  let carried = inlined_first_loop(n, 2);
  let sum = 0;
  for (let j = 0; j < m; j++) {
    %AssertPeeled();
    const pair = new Array(carried, j, "outer");
    if (j === deopt_at) {
      %DeoptimizeNow();
      return pair[0] + pair[1];
    }
    sum += carried + j;
    carried += 1;
  }
  return sum;
}
%PrepareFunctionForOptimization(inlined_first_loop);
%PrepareFunctionForOptimization(peel_inlined_loop_then_second_loop);
assertEquals(44, peel_inlined_loop_then_second_loop(3, 4, -1));
assertEquals(44, peel_inlined_loop_then_second_loop(3, 4, -1));
%OptimizeFunctionOnNextCall(peel_inlined_loop_then_second_loop);
assertEquals(44, peel_inlined_loop_then_second_loop(3, 4, -1));
assertOptimized(peel_inlined_loop_then_second_loop);
assertEquals(8, peel_inlined_loop_then_second_loop(3, 4, 0));
const peel_inlined_loop_body_deopt =
    copyFunctionWithFreshFeedback(peel_inlined_loop_then_second_loop);
%PrepareFunctionForOptimization(peel_inlined_loop_body_deopt);
assertEquals(44, peel_inlined_loop_body_deopt(3, 4, -1));
assertEquals(44, peel_inlined_loop_body_deopt(3, 4, -1));
%OptimizeFunctionOnNextCall(peel_inlined_loop_body_deopt);
assertEquals(12, peel_inlined_loop_body_deopt(3, 4, 2));

// Non-eagerly inlined helper returning an Allocation wraps it in an Identity.
// Threading it through a header phi (`carried`) into a loop-body Allocation
// exercises NodeCloner::Lookup() alias unwrapping for allocations_elide_map
// propagation and cloned deopt frames.
function make_box_non_eager(seed) {
  let v = seed;
  for (let k = 0; k < 2; k++) {
    v += k;
  }
  return new Array(v, "box");
}

function peel_inlined_alloc_identity_in_vobj(n, seed, deopt_at) {
  let carried = make_box_non_eager(seed);
  let escaped = null;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const wrapper = new Array(carried, i, "id");
    if (i === deopt_at) {
      %DeoptimizeNow();
      return wrapper;
    }
    if (i === 0) {
      escaped = wrapper;
    }
    carried = null;
  }
  return escaped;
}
%PrepareFunctionForOptimization(make_box_non_eager);
%PrepareFunctionForOptimization(peel_inlined_alloc_identity_in_vobj);
assertEquals([11, "box"], peel_inlined_alloc_identity_in_vobj(3, 10, -1)[0]);
assertEquals([11, "box"], peel_inlined_alloc_identity_in_vobj(3, 10, -1)[0]);
%OptimizeFunctionOnNextCall(peel_inlined_alloc_identity_in_vobj);
assertSame(null, peel_inlined_alloc_identity_in_vobj(0, 10, -1));
const id_alloc_res = peel_inlined_alloc_identity_in_vobj(3, 10, -1);
assertEquals([11, "box"], id_alloc_res[0]);
assertEquals(0, id_alloc_res[1]);
assertOptimized(peel_inlined_alloc_identity_in_vobj);
assertEquals([11, "box"], peel_inlined_alloc_identity_in_vobj(3, 10, 0)[0]);

// BlockContext + closure Allocation and escaped FixedDoubleArray Allocation
// (`new Array(acc, i + 0.25)`) inside a peeled loop.
function peel_block_context_and_double_array(n, init, deopt_at) {
  let acc = init + 0.5;
  let last_fn = null;
  for (var i = 0; i < n; i++) {
    %AssertPeeled();
    const dbl = new Array(acc, i + 0.25);
    if (i === deopt_at) {
      %DeoptimizeNow();
      return dbl[0] + dbl[1];
    }
    {
      let captured = dbl[0] + dbl[1];
      const fn = () => captured;
      acc = fn();
      last_fn = fn;
    }
  }
  return last_fn ? last_fn() : acc;
}
%PrepareFunctionForOptimization(peel_block_context_and_double_array);
assertEquals(5.25, peel_block_context_and_double_array(3, 1, -1));
assertEquals(5.25, peel_block_context_and_double_array(3, 1, -1));
%OptimizeFunctionOnNextCall(peel_block_context_and_double_array);
assertEquals(1.5, peel_block_context_and_double_array(0, 1, -1));
assertEquals(5.25, peel_block_context_and_double_array(3, 1, -1));
assertOptimized(peel_block_context_and_double_array);
assertEquals(1.75, peel_block_context_and_double_array(3, 1, 0));
const peel_double_loop_deopt =
    copyFunctionWithFreshFeedback(peel_block_context_and_double_array);
%PrepareFunctionForOptimization(peel_double_loop_deopt);
assertEquals(5.25, peel_double_loop_deopt(3, 1, -1));
assertEquals(5.25, peel_double_loop_deopt(3, 1, -1));
%OptimizeFunctionOnNextCall(peel_double_loop_deopt);
assertEquals(5.25, peel_double_loop_deopt(3, 1, 2));

// Elided FixedDoubleArray Allocation capturing an untagged Float64 header phi
// (`acc`) in its VirtualObject slots, materialized on peeled and loop deopts.
function peel_elided_double_array_float64_phi(n, init, deopt_at) {
  let acc = init + 0.5;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    const dbl = new Array(acc, i + 0.25);
    if (i === deopt_at) {
      %DeoptimizeNow();
      return dbl[0] + dbl[1];
    }
    acc += i + 0.25;
  }
  return acc;
}
%PrepareFunctionForOptimization(peel_elided_double_array_float64_phi);
assertEquals(5.25, peel_elided_double_array_float64_phi(3, 1, -1));
assertEquals(5.25, peel_elided_double_array_float64_phi(3, 1, -1));
%OptimizeFunctionOnNextCall(peel_elided_double_array_float64_phi);
assertEquals(1.5, peel_elided_double_array_float64_phi(0, 1, -1));
assertEquals(5.25, peel_elided_double_array_float64_phi(3, 1, -1));
assertOptimized(peel_elided_double_array_float64_phi);
assertEquals(1.75, peel_elided_double_array_float64_phi(3, 1, 0));
const peel_elided_f64_loop_deopt =
    copyFunctionWithFreshFeedback(peel_elided_double_array_float64_phi);
%PrepareFunctionForOptimization(peel_elided_f64_loop_deopt);
assertEquals(5.25, peel_elided_f64_loop_deopt(3, 1, -1));
assertEquals(5.25, peel_elided_f64_loop_deopt(3, 1, -1));
%OptimizeFunctionOnNextCall(peel_elided_f64_loop_deopt);
assertEquals(5.25, peel_elided_f64_loop_deopt(3, 1, 2));

// Pre-loop non-forced-escaping Allocation passed via a dead-after-loop header
// phi (`cur`, cleared to `null` on the backedge) as receiver of a strict
// inlined helper calling an unoptimized function exercises
// ForceEscapeClonedDeoptMaterializedValues newly marking the Allocation
// forced_escaping() on the peeled iteration.
function maybe_lazy_deopt_strict(step, deopt_at) {
  if (step === deopt_at) {
    %DeoptimizeFunction(peel_preloop_alloc_materialized_receiver);
  }
  return step + 1;
}
%NeverOptimizeFunction(maybe_lazy_deopt_strict);

function strict_read_receiver(step, deopt_at) {
  "use strict";
  const inc = maybe_lazy_deopt_strict(step, deopt_at);
  return this ? this.a + inc : inc;
}

function peel_preloop_alloc_materialized_receiver(n, deopt_at) {
  let cur = { a: 42 };
  let sum = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    sum += strict_read_receiver.call(cur, i, deopt_at);
    cur = null;
  }
  return sum;
}
%PrepareFunctionForOptimization(strict_read_receiver);
%PrepareFunctionForOptimization(peel_preloop_alloc_materialized_receiver);
assertEquals(48, peel_preloop_alloc_materialized_receiver(3, -1));
assertEquals(48, peel_preloop_alloc_materialized_receiver(3, -1));
%OptimizeFunctionOnNextCall(peel_preloop_alloc_materialized_receiver);
assertEquals(0, peel_preloop_alloc_materialized_receiver(0, -1));
assertEquals(48, peel_preloop_alloc_materialized_receiver(3, -1));
assertOptimized(peel_preloop_alloc_materialized_receiver);
assertEquals(48, peel_preloop_alloc_materialized_receiver(3, 0));
