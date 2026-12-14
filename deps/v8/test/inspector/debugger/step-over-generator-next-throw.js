// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests stepping over a throw through an optimized Generator.prototype.next.');

const source = `
function* gen(shouldBreak) {
  if (shouldBreak) {
    debugger;
    throw new Error('boom');
  }
  yield 1;
}

function mid(g) {
  return g.next();
}

%PrepareFunctionForOptimization(mid);
mid(gen(false));
mid(gen(false));
%OptimizeFunctionOnNextCall(mid);
mid(gen(false));

function caller(g) {
  return mid(g);
}
%NeverOptimizeFunction(caller);

function outer(g) {
  try {
    caller(g);
  } catch (e) {
    return 42;
  }
  return 0;
}
%NeverOptimizeFunction(outer);
`;

session.setupScriptMap();
contextGroup.addScript(source, 0, 0, 'test.js');

(async () => {
  await Protocol.Debugger.enable();

  const evalPromise =
      Protocol.Runtime.evaluate({expression: 'outer(gen(true))'});
  const p1 = await Protocol.Debugger.oncePaused();
  InspectorTest.log(`Paused in ${p1.params.callFrames[0].functionName}`);
  await session.logSourceLocation(p1.params.callFrames[0].location);

  Protocol.Debugger.stepOver();
  const p2 = await Protocol.Debugger.oncePaused();
  InspectorTest.log(`Paused in ${p2.params.callFrames[0].functionName}`);
  await session.logSourceLocation(p2.params.callFrames[0].location);

  Protocol.Debugger.stepOver();
  const result = await Promise.race([
    Protocol.Debugger.oncePaused().then(msg => ({type: 'paused', msg})),
    evalPromise.then(res => ({type: 'done', res})),
  ]);
  InspectorTest.log(`After stepOver throw: ${result.type}`);
  if (result.type === 'paused') {
    InspectorTest.log(
        `Paused in ${result.msg.params.callFrames[0].functionName}`);
    await session.logSourceLocation(result.msg.params.callFrames[0].location);
    await Protocol.Debugger.resume();
  }
  const evalResult = await evalPromise;
  InspectorTest.log(`Result: ${evalResult.result.result.value}`);
  InspectorTest.completeTest();
})();
