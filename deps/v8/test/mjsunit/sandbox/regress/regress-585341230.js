// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-memory-corruption-api --allow-natives-syntax --expose-gc
// Flags: --turbolev --turbofan --no-maglev-osr
// Flags: --no-optimize-on-next-call-optimizes-to-maglev
// Flags: --concurrent-turbofan-max-threads=1

// Verify that concurrent Turbolev OSR compilation uses the BytecodeArray pinned
// on the main thread rather than re-fetching SharedFunctionInfo's
// trusted_function_data_ on the background thread (which otherwise produces
// out-of-frame tagged OSR slots and underflows EncodeSafepointEntry).

const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const kJSFunctionType = Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE');
const kSharedFunctionInfoType =
    Sandbox.getInstanceTypeIdFor('SHARED_FUNCTION_INFO_TYPE');
const kFeedbackCellType = Sandbox.getInstanceTypeIdFor('FEEDBACK_CELL_TYPE');
const kSfiOffset =
    Sandbox.getFieldOffset(kJSFunctionType, 'shared_function_info');
const kFeedbackCellOffset =
    Sandbox.getFieldOffset(kJSFunctionType, 'feedback_cell');
const kTrustedDataOffset =
    Sandbox.getFieldOffset(kSharedFunctionInfoType, 'trusted_function_data');
const kCellValueOffset = Sandbox.getFieldOffset(kFeedbackCellType, 'value');
// FeedbackVector layout: map(4) + length(4) + invocation_count(4) +
// invocation_count_before_stable(1) + osr_state(1) -> flags(uint16) at 14.
const kFvFlagsOffset = 14;
const kOsrTieringInProgress = 1 << 1;  // FeedbackVector::Flags bit 1

function getSfiAddr(fn) {
  return memory.getUint32(Sandbox.getAddressOf(fn) + kSfiOffset, true) & ~1;
}

function getFvAddr(fn) {
  const cell = memory.getUint32(
      Sandbox.getAddressOf(fn) + kFeedbackCellOffset, true) & ~1;
  return memory.getUint32(cell + kCellValueOffset, true) & ~1;
}

function makeLoopFn(name, padRegs, marker) {
  const vars = [];
  for (let i = 0; i < padRegs; i++) vars.push('v' + i);
  return (0, eval)(
      '(function ' + name + '(n, cbA, cbB) {\n' +
      '  var i = 0, sink = 0, step = 0, t = 0, y;\n' +
      '  var ' + vars.join(',') + ', x;\n' +
      '  for (; i < n; ) {\n' +
      '    sink = (sink + 1) | 0;\n' +
      '    i = (i + step) | 0;\n' +
      '    t = cbA(' + marker + ');\n' +
      '    sink = (sink + t) | 0;\n' +
      '    y = x;\n' +
      '    step = cbB(%CurrentFrameIsTurbofan());\n' +
      '    x = 0;\n' +
      '  }\n' +
      '  if (n < 0) { ' + vars.map(v => v + '=0;').join('') + ' }\n' +
      '  return sink;\n' +
      '})');
}

function blocker(x) {
  return x + 1;
}
%PrepareFunctionForOptimization(blocker);
blocker(1);

const victim = makeLoopFn('victim', 20, 1);
const donor = makeLoopFn('donor', 100, 2);
%NeverOptimizeFunction(donor);

const noopCallbacks = [
  () => 1, () => 1, () => 1, () => 1, () => 1, () => 1, () => 1, () => 1
];
for (let k = 0; k < 8; k++) {
  donor(2, noopCallbacks[k], noopCallbacks[(k + 1) & 7]);
  victim(2, noopCallbacks[k], noopCallbacks[(k + 1) & 7]);
}

function runTest() {
  if (!%IsTurbofanEnabled() || !%IsConcurrentRecompilationSupported()) return;
  %WaitForBackgroundOptimization();

  // Hold the single background compiler thread inside `blocker` so `victim`'s
  // concurrent Turbolev OSR job stays queued after main-thread preparation.
  %BlockAt('TurboshaftMachineLowering', 10000);
  %OptimizeFunctionOnNextCall(blocker, 'concurrent');
  blocker(2);
  assertTrue(%WaitUntilBlocked('TurboshaftMachineLowering', 10000));

  let queued = false;
  function checkQueued() {
    if ((memory.getUint16(getFvAddr(victim) + kFvFlagsOffset, true) &
         kOsrTieringInProgress) !== 0) {
      queued = true;
      return 0x10000000;
    }
    return 1;
  }
  %NeverOptimizeFunction(checkQueued);
  victim(200000, () => 1, checkQueued);
  if (!queued) {
    %Resume('TurboshaftMachineLowering');
  }
  assertTrue(queued);

  // Re-run `donor` right before reading its bytecode in case
  // `--stress-flush-code` flushed it during `victim`'s warmup, and read
  // `donorBytecode` before `getSfiAddr(victim)` in case compaction moves
  // `victim`'s SFI.
  donor(1, noopCallbacks[0], noopCallbacks[1]);
  const donorBytecode =
      memory.getUint32(getSfiAddr(donor) + kTrustedDataOffset, true);
  const victimSfiBefore = getSfiAddr(victim);
  const victimBytecode =
      memory.getUint32(victimSfiBefore + kTrustedDataOffset, true);
  memory.setUint32(victimSfiBefore + kTrustedDataOffset, donorBytecode, true);

  assertTrue(%Resume('TurboshaftMachineLowering'));
  %WaitForBackgroundOptimization();

  // Restore `victim`'s original bytecode (re-querying SFI address in case of
  // compaction during finalization), then enter the OSR loop and trigger a GC
  // stack walk across the safepoint table.
  memory.setUint32(getSfiAddr(victim) + kTrustedDataOffset, victimBytecode,
                   true);

  let observedMarker = 0;
  let inOsr = false;
  let didGc = false;
  function onIterA(marker) {
    observedMarker = marker;
    if (inOsr && !didGc) {
      didGc = true;
      gc();
    }
    return 1;
  }
  function onIterB(isTurbofanFrame) {
    inOsr = isTurbofanFrame;
    return 1;
  }
  %NeverOptimizeFunction(onIterA);
  %NeverOptimizeFunction(onIterB);
  victim(5000, onIterA, onIterB);
  assertEquals(1, observedMarker);
  if ((%GetOptimizationStatus(victim) & V8OptimizationStatus.kMaybeDeopted) ===
      0) {
    assertTrue(didGc);
  }
}

runTest();
