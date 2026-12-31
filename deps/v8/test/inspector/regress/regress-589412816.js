// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-concurrent-recompilation

const {session, contextGroup, Protocol} =
    InspectorTest.start('Debugger.pause inside kNoHeapWrites loop.');

contextGroup.addScript(`
let arm = false;
function maybeArmPause() {
  if (!arm) return;
  console.log('arm');
  inspector.runNestedMessageLoop();
  %ExhaustInterruptBudget(spin);
}
%NeverOptimizeFunction(maybeArmPause);

function spin(n) {
  maybeArmPause();
  let s = 0;
  for (let i = 0; i < n; i++) s = (s + i) & 1023;
  return s;
}
delete spin.name;
Object.setPrototypeOf(spin, (function target() {}).bind());

%PrepareFunctionForOptimization(spin);
spin(10);
spin(10);
%OptimizeFunctionOnNextCall(spin);
spin(10);
arm = true;
`);

Protocol.Debugger.onPaused(async message => {
  const topFrame = message.params.callFrames[0];
  InspectorTest.log('Paused in: ' + topFrame.functionName);
  const res = await Protocol.Debugger.evaluateOnCallFrame({
    callFrameId: topFrame.callFrameId,
    expression: '({a: 1}).b = 2',
    returnByValue: true,
  });
  InspectorTest.log('Evaluated: ' + res.result.result.value);
  await Protocol.Debugger.resume();
});

(async () => {
  await Protocol.Runtime.enable();

  const consolePromise = Protocol.Runtime.onceConsoleAPICalled();
  const evalPromise = Protocol.Runtime.evaluate({
    expression: 'spin(10)',
    returnByValue: true,
  });

  await consolePromise;
  await Protocol.Debugger.enable();
  Protocol.Debugger.pause();
  await Protocol.Runtime.runIfWaitingForDebugger();

  await evalPromise;
  InspectorTest.completeTest();
})();
