// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that collection constructors ignore prototype entry breakpoints ' +
    'on fast array inputs.');

(async function test() {
  await Protocol.Runtime.enable();
  await Protocol.Debugger.enable();

  let entryPauseCount = 0;

  Protocol.Debugger.onPaused(async message => {
    entryPauseCount++;
    await Protocol.Debugger.resume();
  });

  const entryRes = await Protocol.Runtime.evaluate({
    expression: `
      debug(Set.prototype.add);
      const s = new Set([1, 2, 3]);
      undebug(Set.prototype.add);

      debug(Map.prototype.set);
      const m = new Map([[1, 2]]);
      undebug(Map.prototype.set);

      debug(WeakMap.prototype.set);
      const wmKey = {};
      const wm = new WeakMap([[wmKey, 1]]);
      undebug(WeakMap.prototype.set);

      debug(WeakSet.prototype.add);
      const wsElem = {};
      const ws = new WeakSet([wsElem]);
      undebug(WeakSet.prototype.add);

      [s.size, m.get(1), wm.get(wmKey), ws.has(wsElem)].join(',');
    `,
    includeCommandLineAPI: true,
  });
  InspectorTest.log(
      `entry pause count: ${entryPauseCount}, ` +
      `results: ${entryRes.result?.result?.value}, ` +
      `exception: ${Boolean(entryRes.result?.exceptionDetails)}`);

  InspectorTest.completeTest();
})();
