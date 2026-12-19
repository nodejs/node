// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} =
    InspectorTest.start('Tests ExecuteWasmDebugBreaks invariants.');
session.setupScriptMap();

function createLocationRange(scriptId, startColumn, endColumn) {
  return {
    scriptId,
    start: {lineNumber: 0, columnNumber: startColumn},
    end: {lineNumber: 0, columnNumber: endColumn},
  };
}

InspectorTest.runAsyncTestSuite([
  async function testDisableBreaksInEvaluate() {
    const builder = new WasmModuleBuilder();
    builder.addFunction('nop', kSig_i_v)
        .addBody([kExprI32Const, 42])
        .exportFunc();

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();

    const pausedReasons = [];
    Protocol.Debugger.onPaused(async msg => {
      const url = session.getCallFrameUrl(msg.params.callFrames[0]);
      if (url.startsWith('wasm://')) {
        pausedReasons.push(msg.params.reason);
      }
      await Protocol.Debugger.resume();
    });

    await Protocol.Debugger.setInstrumentationBreakpoint(
        {instrumentation: 'beforeScriptExecution'});
    await WasmInspectorTest.instantiate(builder.toArray());

    InspectorTest.log('Evaluating Wasm with disableBreaks: true');
    await Protocol.Runtime.evaluate({
      expression: 'instance.exports.nop()',
      disableBreaks: true,
    });
    InspectorTest.log(
        'Paused reasons after disableBreaks: ' + JSON.stringify(pausedReasons));

    InspectorTest.log('Evaluating Wasm normally (break_on_entry preserved)');
    await Protocol.Runtime.evaluate({
      expression: 'instance.exports.nop()',
    });
    InspectorTest.log(
        'Paused reasons after normal eval: ' + JSON.stringify(pausedReasons));

    Protocol.Debugger.onPaused(null);
    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },

  async function testPauseAfterInstrumentation() {
    const builder = new WasmModuleBuilder();
    builder.addFunction('main', kSig_i_v)
        .addBody([kExprI32Const, 42])
        .exportFunc();

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();

    const pausedReasons = [];
    Protocol.Debugger.onPaused(async msg => {
      const url = session.getCallFrameUrl(msg.params.callFrames[0]);
      const reason = msg.params.reason;
      if (url.startsWith('wasm://')) {
        pausedReasons.push(reason);
        if (reason === 'instrumentation') {
          await Protocol.Debugger.pause();
        }
      }
      await Protocol.Debugger.resume();
    });

    await Protocol.Debugger.setInstrumentationBreakpoint(
        {instrumentation: 'beforeScriptExecution'});
    await WasmInspectorTest.instantiate(builder.toArray());

    await Protocol.Runtime.evaluate({expression: 'instance.exports.main()'});
    InspectorTest.log('Paused reasons: ' + JSON.stringify(pausedReasons));

    Protocol.Debugger.onPaused(null);
    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },

  async function testPauseOnNextCallSkipsBlackboxedWasm() {
    const builder = new WasmModuleBuilder();
    const imp = builder.addImport('env', 'jsTarget', kSig_v_v);
    builder.addFunction('callJs', kSig_v_v)
        .addBody([kExprCallFunction, imp])
        .exportFunc();

    contextGroup.addScript(
        'function jsTarget() { return 1; }\n//# sourceURL=target.js');

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();
    await Protocol.Debugger.setBlackboxPatterns({patterns: ['wasm://']});

    await WasmInspectorTest.instantiate(
        builder.toArray(), 'bbInstance', '{env: {jsTarget}}');

    const evalPromise = Protocol.Runtime.evaluate({
      expression:
          'inspector.callWithScheduledBreak(bbInstance.exports.callJs, "break", "")',
    });
    const paused = await Protocol.Debugger.oncePaused();
    InspectorTest.log(
        'Paused in function: ' + paused.params.callFrames[0].functionName);
    await Protocol.Debugger.resume();
    await evalPromise;

    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },

  async function testNeverPauseHereWhileStepping() {
    const builder = new WasmModuleBuilder();
    const trap1 = builder.addFunction('trap1', kSig_v_v)
                      .addBody([kExprNop, kExprUnreachable])
                      .exportFunc();
    const trap2 = builder.addFunction('trap2', kSig_v_v)
                      .addBody([kExprNop, kExprUnreachable])
                      .exportFunc();

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();
    await Protocol.Debugger.setPauseOnExceptions({state: 'all'});
    WasmInspectorTest.instantiate(builder.toArray());
    const [, {params: wasmScript}] =
        await Protocol.Debugger.onceScriptParsed(2);
    const scriptId = wasmScript.scriptId;

    const nop1Offset = trap1.body_offset;
    const unreach1Offset = trap1.body_offset + 1;
    const unreach2Offset = trap2.body_offset + 1;

    const bp1 = await Protocol.Debugger.setBreakpoint(
        {location: {scriptId, lineNumber: 0, columnNumber: nop1Offset}});
    await Protocol.Debugger.setBreakpoint({
      location: {scriptId, lineNumber: 0, columnNumber: unreach1Offset},
      condition: 'false',
    });

    // Subcase A: stepOver onto kExprUnreachable with 'false' breakpoint.
    let pausedEvents = [];
    let evalPromise = Protocol.Runtime.evaluate({
      expression: 'try { instance.exports.trap1(); } catch (e) {}',
    });
    const p1 = await Protocol.Debugger.oncePaused();
    pausedEvents.push(p1.params.reason);
    Protocol.Debugger.stepOver();
    const p2 = await Protocol.Debugger.oncePaused();
    pausedEvents.push(p2.params.reason);
    Protocol.Debugger.onPaused(async msg => {
      pausedEvents.push(msg.params.reason);
      await Protocol.Debugger.resume();
    });
    await Protocol.Debugger.resume();
    await evalPromise;
    Protocol.Debugger.onPaused(null);
    InspectorTest.log('Subcase A pauses: ' + JSON.stringify(pausedEvents));

    // Subcase B: stepOver with skipList skipping kExprUnreachable.
    pausedEvents = [];
    const skipList = [
      createLocationRange(scriptId, unreach1Offset, unreach1Offset + 1),
    ];
    evalPromise = Protocol.Runtime.evaluate({
      expression: 'try { instance.exports.trap1(); } catch (e) {}',
    });
    const p3 = await Protocol.Debugger.oncePaused();
    pausedEvents.push(p3.params.reason);
    Protocol.Debugger.onPaused(async msg => {
      pausedEvents.push(msg.params.reason);
      await Protocol.Debugger.resume();
    });
    Protocol.Debugger.stepOver({skipList});
    await evalPromise;
    Protocol.Debugger.onPaused(null);
    InspectorTest.log('Subcase B pauses: ' + JSON.stringify(pausedEvents));

    await Protocol.Debugger.removeBreakpoint(
        {breakpointId: bp1.result.breakpointId});

    // Subcase C: multiple 'false' conditional breakpoints at the same offset.
    const session2 = contextGroup.connect();
    await session2.Protocol.Debugger.enable();
    await Protocol.Debugger.setBreakpoint({
      location: {scriptId, lineNumber: 0, columnNumber: unreach2Offset},
      condition: 'false',
    });
    await session2.Protocol.Debugger.setBreakpoint({
      location: {scriptId, lineNumber: 0, columnNumber: unreach2Offset},
      condition: '1 === 2',
    });
    let exceptionPaused = false;
    Protocol.Debugger.onPaused(async () => {
      exceptionPaused = true;
      await Protocol.Debugger.resume();
    });
    session2.Protocol.Debugger.onPaused(async () => {
      await session2.Protocol.Debugger.resume();
    });
    await Protocol.Runtime.evaluate({
      expression: 'try { instance.exports.trap2(); } catch (e) {}',
    });
    Protocol.Debugger.onPaused(null);
    session2.disconnect();
    InspectorTest.log(
        'Subcase C exception paused with multiple false breakpoints: ' +
        exceptionPaused);

    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },
]);
