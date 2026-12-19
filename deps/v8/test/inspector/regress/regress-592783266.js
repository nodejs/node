// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing

const {session, contextGroup, Protocol} =
    InspectorTest.start('Regression test for crbug.com/592783266.');

// Build a victim function whose original source has a block comment padded to
// match a modified source declaring extra local variables.
const extraLocals = ',x1=0,x2=0,x3=0,x4=0,x5=0,x6=0,x7=0,x8=0,x9=0,x10=0';
const padding = '/*' + ' '.repeat(extraLocals.length - 4) + '*/';
const origSource =
    `function victim(shouldBreak) { var v = 1${padding}; ` +
    `if (shouldBreak) inspector.breakProgram('', ''); }`;
const modifiedSource =
    `function victim(shouldBreak) { var v = 1${extraLocals}; ` +
    `if (shouldBreak) inspector.breakProgram('', ''); }`;

contextGroup.addScript(origSource, 0, 0, 'victim.js');

contextGroup.addScript(`
const modifiedSource = ${JSON.stringify(modifiedSource)};

// Replace victim's Script::source in the sandbox after compilation so
// ScopeIterator reparses more local variables than BytecodeArray's
// register_count().
function swapScriptSource() {
  const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
  const sfiAddr = Sandbox.readObjectField(victim, 'shared_function_info') - 1;
  const sfiType = Sandbox.getInstanceTypeIdFor('SHARED_FUNCTION_INFO_TYPE');
  const scriptOffset = Sandbox.getFieldOffset(sfiType, 'script');
  const scriptAddr = mem.getUint32(sfiAddr + scriptOffset, true) - 1;
  const scriptType = Sandbox.getInstanceTypeIdFor('SCRIPT_TYPE');
  const sourceOffset = Sandbox.getFieldOffset(scriptType, 'source');
  const modifiedTagged = (Sandbox.getAddressOf(modifiedSource) | 1) >>> 0;
  mem.setUint32(scriptAddr + sourceOffset, modifiedTagged, true);
}
`);

Protocol.Debugger.onPaused(async message => {
  const callFrameId = message.params.callFrames[0].callFrameId;
  // While paused inside inspector.breakProgram(), an ApiCallbackExitFrame sits
  // below victim's register file, extending ComputeExpressionsCount() past
  // BytecodeArray::register_count(). Scope inspection on pause and
  // setVariableValue past register_count() must terminate safely via SBXCHECK
  // instead of reading or writing API frame slots.
  for (let i = 1; i <= 10; i++) {
    await Protocol.Debugger.setVariableValue({
      scopeNumber: 0,
      variableName: 'x' + i,
      newValue: {value: 0x1234},
      callFrameId,
    });
  }
  InspectorTest.log('FAIL: setVariableValue past register_count succeeded');
  await Protocol.Debugger.resume();
  InspectorTest.completeTest();
});

(async () => {
  await Protocol.Debugger.enable();
  // Compile victim with source positions before swapping Script::source.
  await Protocol.Runtime.evaluate({expression: 'victim(false);'});
  await Protocol.Runtime.evaluate({expression: 'swapScriptSource();'});
  Protocol.Runtime.evaluate({expression: 'victim(true);'});
})();
