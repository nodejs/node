// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests WasmValueObject normalization and descriptor prototype isolation');

const builder = new WasmModuleBuilder();
const pauseImport = builder.addImport('env', 'pause', kSig_v_v);
builder.addGlobal(kWasmI32, true, false, wasmI32Const(7)).exportAs('g0');
builder.addFunction('run', kSig_i_i, ['x'])
    .addBody([
      kExprLocalGet, 0,
      kExprCallFunction, pauseImport,
    ])
    .exportFunc();
const moduleBytes = builder.toArray();

contextGroup.addScript(`
let polluted = false;
function pause() {
  debugger;
}
function instantiate(bytes) {
  const buf = new Uint8Array(bytes).buffer;
  const mod = new WebAssembly.Module(buf);
  return new WebAssembly.Instance(mod, {env: {pause}});
}
class Base {
  constructor(target) { return target; }
}
class OnePrivateField extends Base {
  #a;
}
class ManyPrivateFields extends Base {
  #p00; #p01; #p02; #p03; #p04; #p05; #p06; #p07;
  #p08; #p09; #p10; #p11; #p12; #p13; #p14; #p15;
  #p16; #p17; #p18; #p19; #p20; #p21; #p22; #p23;
}
`, 0, 0, 'test.js');

async function pauseInWasm(fn) {
  const runPromise = Protocol.Runtime.evaluate({
    expression: 'instance.exports.run(42)',
  });
  const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
  const wasmFrame = callFrames.find(f => f.functionName === '$run');
  try {
    await fn(wasmFrame);
  } finally {
    await Protocol.Debugger.resume();
    await runPromise;
  }
}

async function logWasmValue(label, remoteObject) {
  const {result: {result: props}} = await Protocol.Runtime.getProperties({
    objectId: remoteObject.objectId,
    ownProperties: true,
  });
  const typeProp = props.find(p => p.name === 'type');
  const valueProp = props.find(p => p.name === 'value');
  InspectorTest.log(
      `${label}: subtype=${remoteObject.subtype}, ` +
      `description=${JSON.stringify(remoteObject.description)}, ` +
      `type=${JSON.stringify(typeProp?.value?.value)}, ` +
      `value=${JSON.stringify(valueProp?.value?.value)}`);
}

InspectorTest.runAsyncTestSuite([
  async function setup() {
    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();
    await Protocol.Runtime.evaluate({
      expression: `var instance = instantiate(${JSON.stringify(moduleBytes)});`,
    });
  },

  async function testObjectPrototypeDescriptorPollution() {
    await Protocol.Runtime.evaluate({
      expression: `
        polluted = false;
        Object.defineProperty(Object.prototype, 'get', {
          configurable: true,
          get() { polluted = true; throw this.value; },
        });
        Object.defineProperty(Object.prototype, 'set', {
          configurable: true,
          get() { polluted = true; throw this.value; },
        });
      `,
    });
    try {
      await pauseInWasm(async (wasmFrame) => {
        const localScope = wasmFrame.scopeChain.find(s => s.type === 'local');
        const {result: {result: localProps}} =
            await Protocol.Runtime.getProperties({
              objectId: localScope.object.objectId,
            });
        for (const p of localProps) {
          InspectorTest.log(
              `local ${p.name}: writable=${p.writable}, ` +
              `enumerable=${p.enumerable}, configurable=${p.configurable}, ` +
              `wasThrown=${!!p.wasThrown}`);
          await logWasmValue(`local ${p.name}`, p.value);
        }

        const stackScope = wasmFrame.scopeChain.find(
            s => s.type === 'wasm-expression-stack');
        const {result: {result: stackScopeProps}} =
            await Protocol.Runtime.getProperties({
              objectId: stackScope.object.objectId,
            });
        const stackObj = stackScopeProps.find(p => p.name === 'stack').value;
        const {result: {result: stackProps}} =
            await Protocol.Runtime.getProperties({
              objectId: stackObj.objectId,
            });
        for (const p of stackProps) {
          InspectorTest.log(
              `stack[${p.name}]: writable=${p.writable}, ` +
              `enumerable=${p.enumerable}, configurable=${p.configurable}, ` +
              `wasThrown=${!!p.wasThrown}`);
          await logWasmValue(`stack[${p.name}]`, p.value);
        }

        const moduleScope = wasmFrame.scopeChain.find(s => s.type === 'module');
        const {result: {result: moduleProps}} =
            await Protocol.Runtime.getProperties({
              objectId: moduleScope.object.objectId,
            });
        const globalsObj = moduleProps.find(p => p.name === 'globals').value;
        const {result: {result: globalProps}} =
            await Protocol.Runtime.getProperties({
              objectId: globalsObj.objectId,
            });
        for (const p of globalProps) {
          InspectorTest.log(
              `global ${p.name}: writable=${p.writable}, ` +
              `enumerable=${p.enumerable}, configurable=${p.configurable}, ` +
              `wasThrown=${!!p.wasThrown}`);
          await logWasmValue(`global ${p.name}`, p.value);
        }

        const {result: {result: descCheck}} =
            await Protocol.Debugger.evaluateOnCallFrame({
              callFrameId: wasmFrame.callFrameId,
              expression: `(() => {
                const ld = Object.getOwnPropertyDescriptor(locals, '$x');
                const sd = Object.getOwnPropertyDescriptor(stack, 0);
                return JSON.stringify({
                  local: {
                    writable: ld.writable,
                    enumerable: ld.enumerable,
                    configurable: ld.configurable,
                    type: ld.value.type,
                    value: ld.value.value,
                  },
                  stack: {
                    writable: sd.writable,
                    enumerable: sd.enumerable,
                    configurable: sd.configurable,
                    type: sd.value.type,
                    value: sd.value.value,
                  },
                  polluted,
                });
              })()`,
            });
        InspectorTest.log(`descriptor check: ${descCheck.value}`);

        const {result: {result: sideEffectFreeCheck, exceptionDetails}} =
            await Protocol.Debugger.evaluateOnCallFrame({
              callFrameId: wasmFrame.callFrameId,
              throwOnSideEffect: true,
              expression:
                  'Object.getOwnPropertyDescriptor(locals, "$x").value.type + ' +
                  '":" + Object.getOwnPropertyDescriptor(stack, 0).value.value',
            });
        InspectorTest.log(
            `side-effect-free descriptor: ${sideEffectFreeCheck?.value}, ` +
            `threw=${!!exceptionDetails}`);
      });
    } finally {
      await Protocol.Runtime.evaluate({
        expression: `
          delete Object.prototype.get;
          delete Object.prototype.set;
        `,
      });
    }
  },

  async function testWasmValueObjectNormalizedAsPrototype() {
    await pauseInWasm(async (wasmFrame) => {
      const {result: {result}} = await Protocol.Debugger.evaluateOnCallFrame({
        callFrameId: wasmFrame.callFrameId,
        expression: '(() => { const w = $x; Object.create(w); return w; })()',
      });
      await logWasmValue('Object.create(wvo)', result);
    });
  },

  async function testWasmValueObjectFastMapTransition() {
    await pauseInWasm(async (wasmFrame) => {
      const {result: {result}} = await Protocol.Debugger.evaluateOnCallFrame({
        callFrameId: wasmFrame.callFrameId,
        expression: `(() => {
          const w = $x;
          try { new OnePrivateField(w); } catch (e) {
            if (!(e instanceof TypeError)) throw e;
          }
          return w;
        })()`,
      });
      await logWasmValue('OnePrivateField(wvo)', result);
    });
  },

  async function testWasmValueObjectNormalizedWithPrivateFields() {
    await pauseInWasm(async (wasmFrame) => {
      const {result: {result}} = await Protocol.Debugger.evaluateOnCallFrame({
        callFrameId: wasmFrame.callFrameId,
        expression: `(() => {
          const w = $x;
          try { new ManyPrivateFields(w); } catch (e) {
            if (!(e instanceof TypeError)) throw e;
          }
          return w;
        })()`,
      });
      await logWasmValue('ManyPrivateFields(wvo)', result);
    });
  },

  async function testWasmValueObjectSlowToFastOutOfObject() {
    await pauseInWasm(async (wasmFrame) => {
      const {result: {result}} = await Protocol.Debugger.evaluateOnCallFrame({
        callFrameId: wasmFrame.callFrameId,
        expression: `(() => {
          const w = $x;
          try { new ManyPrivateFields(w); } catch (e) {
            if (!(e instanceof TypeError)) throw e;
          }
          for (const _ in Object.create(w)) {}
          return w;
        })()`,
      });
      await logWasmValue('SlowToFast(wvo)', result);
    });
  },
]);
