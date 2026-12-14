// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests scope and context synchronization for class literals, return ' +
    'positions after breakpoint removal, popped with scopes, recursive ' +
    'direct eval, and debug-evaluate contexts.');

contextGroup.addScript(`
const proxyBase = new Proxy(class {}, {
  get(target, prop, receiver) {
    if (prop === 'prototype') debugger;
    return Reflect.get(target, prop, receiver);
  }
});
proxyBase.tag = 'proxy_receiver_ok';

function classStaticBlockReceiver() {
  eval('');
  let localVal = 42;
  (() => localVal)();
  {
    let scoped = this;
    new class {
      static {
        debugger;
      }
    }();
  }
}

function classStaticBlockWithInnerExtends() {
  eval('');
  {
    let scoped = this;
    new class extends (class Inner {}) {
      static {
        debugger;
      }
    }();
  }
}

function classStaticBlockWithComputedClassKey() {
  eval('');
  {
    let scoped = this;
    new class {
      [class Key { #k = 1; }]() {}
      static {
        debugger;
      }
    }();
  }
}

function classStaticBlockInWith() {
  with ({withProp: 'static_inner_with'}) {
    new class {
      static {
        debugger;
      }
    }();
  }
}

function classExtendsThisReceiver() {
  eval('');
  let localVal = 42;
  (() => localVal)();
  new class extends this {}();
}

function classExtendsThisInWith() {
  with ({withProp: 'extends_inner_with'}) {
    new class extends this {}();
  }
}

with ({withProp: 'outer_with'}) {
  function classStaticBlockNestedInWith() {
    new class {
      static {
        debugger;
      }
    }();
  }

  function classExtendsThisNestedInWith() {
    new class extends this {}();
  }

  function returnInForNestedInWith() {
    for (let x = 0; x < 1; x++) return (() => x + 10)();
  }

  function returnInBracelessWith() {
    with ({inner: 1}) return 88;
  }
}

function returnInForAfterRemoveBp() {
  eval('');
  let outerVal = 99;
  for (let x = 0; x < 1; x++) return (() => x + outerVal)();
}

function returnInBlockAfterRemoveBp() {
  eval('');
  let outerVal = 99;
  {
    let inner = 1;
    (() => inner + outerVal)();
    return 123;
  }
}

function returnInTryFinallyWithAfterRemoveBp() {
  try {
    with ({innerProp: 7}) {
      return 66;
    }
  } finally {}
}

// Align the start offset of outerFn's FUNCTION_SCOPE (offset 36, at '(') with
// the CLASS_SCOPE start offset (offset 36, at 'class') inside the direct eval.
function runDirectEvalStaticBlockOffsetCollision() {
  return eval(
      '                    function outerFn() { let callerVar = 777; ' +
      '(() => callerVar)(); ' +
      'eval("                                new class { get #p() { return 1; } set #p(v) {} static { debugger; } }()"); ' +
      '} outerFn();');
}

function runDirectEvalExtendsThisOffsetCollision() {
  return eval(
      '                    function outerFn() { let callerVar = 888; ' +
      '(() => callerVar)(); ' +
      'eval("                                new class extends this { get #p() { return 1; } set #p(v) {} }()"); ' +
      '} outerFn.call(proxyBase);');
}

function runDirectEvalReturnRemoveBp() {
  return eval(
      '              { let a = 31, b = 42; (() => a + b)(); ' +
      'eval("(function() { for (let x = 1, f = () => x; x < 2; x++) return 99; })()\\\\n//# sourceURL=inner-ret.js"); }');
}

function runDefineClassThrowInWith() {
  try {
    with ({withProp: 7}) {
      new class extends 42 {
        get #p() { return 1; }
        set #p(v) {}
      }();
    }
  } catch (e) {}
}

function runDefineClassThrowInDirectEval() {
  try {
    eval(
        '            { let a = 11, b = 22; (() => a + b)(); ' +
        'eval("        new class extends 42 { get #p() { return 1; } set #p(v) {} }();"); }');
  } catch (e) {}
}

function runNamedFunctionExprClosure() {
  return (function NamedExpr() {
    return (function inner() {
      const ref = NamedExpr;
      new class {
        static {
          debugger;
        }
      }();
      return typeof ref;
    })();
  })();
}

async function asyncReturnPoppedWith() {
  try {
    with ({withProp: 'async_with'}) {
      return {
        get then() {
          debugger;
          return undefined;
        }
      };
    }
  } finally {}
}

function usingDisposePoppedWith() {
  {
    using d = {
      [Symbol.dispose]() {
        debugger;
      }
    };
    with ({withProp: 'using_with'}) {
      globalThis.usingMarker = 1;
    }
  }
}

function pauseInBlockForDebugEvalCollision() {
  eval(
      '                    { let blockVal = "orig_block"; ' +
      '(() => blockVal)(); debugger; }');
}
//# sourceURL=test.js`);

function describe(remoteObject) {
  if (!remoteObject) return '<none>';
  if (remoteObject.type === 'string') return JSON.stringify(remoteObject.value);
  if (remoteObject.type === 'boolean') return String(remoteObject.value);
  return remoteObject.description || String(remoteObject.value);
}

async function logScopeChain(callFrame) {
  for (let i = 0; i < callFrame.scopeChain.length; ++i) {
    const scope = callFrame.scopeChain[i];
    const reason = scope.emptyReason ? ` (${scope.emptyReason})` : '';
    InspectorTest.log(`  [${i}] ${scope.type}${reason}`);
    if (scope.type === 'global' || scope.type === 'script') continue;
    const {result: {result: variables}} = await Protocol.Runtime.getProperties(
        {objectId: scope.object.objectId, ownProperties: true});
    for (const variable of variables) {
      const value = 'value' in variable ? describe(variable.value) :
                                          '<value_unavailable>';
      InspectorTest.log(`      ${variable.name} : ${value}`);
    }
  }
}

async function evalOnFrame(callFrame, expression) {
  const {result: {result, exceptionDetails}} =
      await Protocol.Debugger.evaluateOnCallFrame(
          {callFrameId: callFrame.callFrameId, expression});
  if (exceptionDetails) {
    InspectorTest.log(
        `  ${expression} -> exception: ` +
        `${exceptionDetails.exception.className}`);
  } else {
    InspectorTest.log(`  ${expression} = ${describe(result)}`);
  }
}

InspectorTest.runAsyncTestSuite([
  async function setUp() {
    await Protocol.Debugger.enable();
    await Protocol.Runtime.enable();
  },

  async function testClassStaticBlockContextReceiver() {
    const evaluated = Protocol.Runtime.evaluate(
        {expression: 'classStaticBlockReceiver.call({tag: "static_ok"})'});
    const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
    const callerFrame =
        callFrames.find(f => f.functionName === 'classStaticBlockReceiver');
    InspectorTest.log(`Caller frame: ${callerFrame.functionName}`);
    await logScopeChain(callerFrame);
    await evalOnFrame(callerFrame, 'this.tag');
    await evalOnFrame(callerFrame, 'scoped.tag');
    await evalOnFrame(callerFrame, 'localVal');
    await Protocol.Debugger.resume();
    await evaluated;

    for (const fn of [
           'classStaticBlockWithInnerExtends',
           'classStaticBlockWithComputedClassKey',
         ]) {
      const evalInner = Protocol.Runtime.evaluate(
          {expression: `${fn}.call({tag: "inner_ok"})`});
      const {params: {callFrames: frames}} =
          await Protocol.Debugger.oncePaused();
      const caller = frames.find(f => f.functionName === fn);
      InspectorTest.log(`Caller frame: ${caller.functionName}`);
      await evalOnFrame(caller, 'this.tag');
      await evalOnFrame(caller, 'scoped.tag');
      await Protocol.Debugger.resume();
      await evalInner;
    }
  },

  async function testClassStaticBlockInWith() {
    const evaluated =
        Protocol.Runtime.evaluate({expression: 'classStaticBlockInWith()'});
    const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
    const callerFrame =
        callFrames.find(f => f.functionName === 'classStaticBlockInWith');
    InspectorTest.log(`Caller frame: ${callerFrame.functionName}`);
    await logScopeChain(callerFrame);
    await evalOnFrame(callerFrame, 'withProp');
    await Protocol.Debugger.resume();
    await evaluated;

    const nestedEval = Protocol.Runtime.evaluate(
        {expression: 'classStaticBlockNestedInWith()'});
    const {params: {callFrames: nestedFrames}} =
        await Protocol.Debugger.oncePaused();
    const nestedCaller = nestedFrames.find(
        f => f.functionName === 'classStaticBlockNestedInWith');
    InspectorTest.log(`Caller frame: ${nestedCaller.functionName}`);
    await logScopeChain(nestedCaller);
    await evalOnFrame(nestedCaller, 'withProp');
    await Protocol.Debugger.resume();
    await nestedEval;
  },

  async function testClassExtendsThisInWithAndReceiver() {
    const evalRecv = Protocol.Runtime.evaluate(
        {expression: 'classExtendsThisReceiver.call(proxyBase)'});
    const {params: {callFrames: recvFrames}} =
        await Protocol.Debugger.oncePaused();
    const recvCaller =
        recvFrames.find(f => f.functionName === 'classExtendsThisReceiver');
    InspectorTest.log(`Caller frame: ${recvCaller.functionName}`);
    await logScopeChain(recvCaller);
    await evalOnFrame(recvCaller, 'this.tag');
    await evalOnFrame(recvCaller, 'localVal');
    await Protocol.Debugger.resume();
    await evalRecv;

    const evalWith = Protocol.Runtime.evaluate(
        {expression: 'classExtendsThisInWith.call(proxyBase)'});
    const {params: {callFrames: withFrames}} =
        await Protocol.Debugger.oncePaused();
    const withCaller =
        withFrames.find(f => f.functionName === 'classExtendsThisInWith');
    InspectorTest.log(`Caller frame: ${withCaller.functionName}`);
    await logScopeChain(withCaller);
    await evalOnFrame(withCaller, 'withProp');
    await Protocol.Debugger.resume();
    await evalWith;

    const evalNested = Protocol.Runtime.evaluate(
        {expression: 'classExtendsThisNestedInWith.call(proxyBase)'});
    const {params: {callFrames: nestedFrames}} =
        await Protocol.Debugger.oncePaused();
    const nestedCaller = nestedFrames.find(
        f => f.functionName === 'classExtendsThisNestedInWith');
    InspectorTest.log(`Caller frame: ${nestedCaller.functionName}`);
    await logScopeChain(nestedCaller);
    await evalOnFrame(nestedCaller, 'withProp');
    await Protocol.Debugger.resume();
    await evalNested;
  },

  async function testClassDirectEvalOffsetCollisionAndDefineClassThrow() {
    for (const expr of [
           'runDirectEvalStaticBlockOffsetCollision()',
           'runDirectEvalExtendsThisOffsetCollision()',
         ]) {
      InspectorTest.log(`Case: ${expr}`);
      const evaluated = Protocol.Runtime.evaluate({expression: expr});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const evalFrame = callFrames[1];
      await logScopeChain(evalFrame);
      await evalOnFrame(evalFrame, 'callerVar');
      await Protocol.Debugger.resume();
      await evaluated;
    }

    await Protocol.Debugger.setPauseOnExceptions({state: 'all'});
    {
      const evaluated = Protocol.Runtime.evaluate(
          {expression: 'runDefineClassThrowInWith()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      InspectorTest.log('DefineClass throw in with:');
      await logScopeChain(callFrames[0]);
      await evalOnFrame(callFrames[0], 'withProp');
      await Protocol.Debugger.resume();
      await evaluated;
    }
    {
      const evaluated = Protocol.Runtime.evaluate(
          {expression: 'runDefineClassThrowInDirectEval()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      InspectorTest.log('DefineClass throw in direct eval:');
      await logScopeChain(callFrames[0]);
      await evalOnFrame(callFrames[0], 'a + b');
      await Protocol.Debugger.resume();
      await evaluated;
    }
    await Protocol.Debugger.setPauseOnExceptions({state: 'none'});
  },

  async function testClassStaticBlockInModuleAndTopLevelScript() {
    const pausedMod = Protocol.Debugger.oncePaused();
    contextGroup.addModule(
        `export let exported = 123;
new class C {
  #priv = 1;
  static {
    debugger;
  }
}();`,
        'test-module.mjs');
    const {params: {callFrames: modFrames}} = await pausedMod;
    InspectorTest.log('Module caller frame:');
    await logScopeChain(modFrames[1]);
    await evalOnFrame(modFrames[1], 'exported');
    await Protocol.Debugger.resume();

    const scriptEval = Protocol.Runtime.evaluate({
      expression: `let topVal = 55;
new class {
  static {
    debugger;
  }
}();`,
    });
    const {params: {callFrames: scriptFrames}} =
        await Protocol.Debugger.oncePaused();
    InspectorTest.log('Top-level script caller frame:');
    await logScopeChain(scriptFrames[1]);
    await evalOnFrame(scriptFrames[1], 'topVal');
    await Protocol.Debugger.resume();
    await scriptEval;
  },

  async function testReturnPositionAfterRemoveBreakpoint() {
    // 1. Braceless `for` return in returnInForAfterRemoveBp (line 96, col 59).
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'test.js',
            lineNumber: 96,
            columnNumber: 59,
          });
      const evaluated = Protocol.Runtime.evaluate({
        expression: 'returnInForAfterRemoveBp.call({tag: "for_ret_ok"})',
      });
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in ${topFrame.functionName}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      await evalOnFrame(topFrame, 'this.tag');
      await evalOnFrame(topFrame, 'outerVal = 100');
      await evalOnFrame(topFrame, 'outerVal');
      await evalOnFrame(topFrame, 'typeof x');
      const setRet =
          await Protocol.Debugger.setReturnValue({newValue: {value: 999}});
      InspectorTest.log(
          `  setReturnValue = ${setRet.error ? setRet.error.message : 'ok'}`);
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }

    // 2. Braced block return in returnInBlockAfterRemoveBp (line 105, col 14).
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'test.js',
            lineNumber: 105,
            columnNumber: 14,
          });
      const evaluated = Protocol.Runtime.evaluate({
        expression: 'returnInBlockAfterRemoveBp.call({tag: "blk_ret_ok"})',
      });
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in ${topFrame.functionName}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      await evalOnFrame(topFrame, 'this.tag');
      await evalOnFrame(topFrame, 'outerVal');
      await evalOnFrame(topFrame, 'typeof inner');
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }

    // 3. Contextless function nested in `with` returning from braceless `for`
    // (line 85, col 55).
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'test.js',
            lineNumber: 85,
            columnNumber: 55,
          });
      const evaluated = Protocol.Runtime.evaluate(
          {expression: 'returnInForNestedInWith()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in ${topFrame.functionName}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      const {result: {scopeChain}} = await Protocol.Debugger.getScopeChain(
          {callFrameId: topFrame.callFrameId});
      await logScopeChain({scopeChain});
      await evalOnFrame(topFrame, 'withProp');
      await evalOnFrame(topFrame, 'typeof x');
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }

    // 4. Braceless `with` return nested in outer `with` (line 89, col 31).
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'test.js',
            lineNumber: 89,
            columnNumber: 31,
          });
      const evaluated =
          Protocol.Runtime.evaluate({expression: 'returnInBracelessWith()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in ${topFrame.functionName}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      await evalOnFrame(topFrame, 'withProp');
      await evalOnFrame(topFrame, 'typeof inner');
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }

    // 5. `try { with { return } } finally {}` (line 112, col 15).
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'test.js',
            lineNumber: 112,
            columnNumber: 15,
          });
      const evaluated = Protocol.Runtime.evaluate(
          {expression: 'returnInTryFinallyWithAfterRemoveBp()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in ${topFrame.functionName}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      await evalOnFrame(topFrame, 'typeof innerProp');
      const setRet =
          await Protocol.Debugger.setReturnValue({newValue: {value: 77}});
      InspectorTest.log(
          `  setReturnValue = ${setRet.error ? setRet.error.message : 'ok'}`);
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }

    // 6. Direct eval offset-aligned braceless `for` return after
    // removeBreakpoint.
    {
      const {result: {breakpointId}} =
          await Protocol.Debugger.setBreakpointByUrl({
            url: 'inner-ret.js',
            lineNumber: 0,
            columnNumber: 65,
          });
      const evaluated = Protocol.Runtime.evaluate(
          {expression: 'runDirectEvalReturnRemoveBp()'});
      const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
      const topFrame = callFrames[0];
      InspectorTest.log(
          `Paused in direct-eval return at ${topFrame.location.lineNumber}:${
              topFrame.location.columnNumber}, returnValue = ${
              describe(topFrame.returnValue)}`);
      await Protocol.Debugger.removeBreakpoint({breakpointId});
      await evalOnFrame(topFrame, 'a + b');
      await evalOnFrame(topFrame, 'typeof x');
      await Protocol.Debugger.resume();
      InspectorTest.log(
          `Result: ${describe((await evaluated).result.result)}`);
    }
  },

  async function testPoppedWithScopeInAsyncReturnAndUsingDispose() {
    const asyncEval =
        Protocol.Runtime.evaluate({expression: 'asyncReturnPoppedWith()'});
    const {params: {callFrames: asyncFrames}} =
        await Protocol.Debugger.oncePaused();
    const asyncCaller =
        asyncFrames.find(f => f.functionName === 'asyncReturnPoppedWith');
    InspectorTest.log(`Caller frame: ${asyncCaller.functionName}`);
    await logScopeChain(asyncCaller);
    await evalOnFrame(asyncCaller, 'typeof withProp');
    await Protocol.Debugger.resume();
    await asyncEval;

    const usingEval =
        Protocol.Runtime.evaluate({expression: 'usingDisposePoppedWith()'});
    const {params: {callFrames: usingFrames}} =
        await Protocol.Debugger.oncePaused();
    const usingCaller =
        usingFrames.find(f => f.functionName === 'usingDisposePoppedWith');
    InspectorTest.log(`Caller frame: ${usingCaller.functionName}`);
    await logScopeChain(usingCaller);
    await evalOnFrame(usingCaller, 'typeof d');
    await Protocol.Debugger.resume();
    await usingEval;
  },

  async function testDebugEvaluateContextCrossScriptBlockCollision() {
    const pauseEval = Protocol.Runtime.evaluate(
        {expression: 'pauseInBlockForDebugEvalCollision()'});
    const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
    await Protocol.Debugger.evaluateOnCallFrame({
      callFrameId: callFrames[0].callFrameId,
      expression:
          '                    for (let loopVar of ' +
          '(globalThis.debugEvalClosure = () => { debugger; }, ' +
          'globalThis.debugEvalClassClosure = () => { ' +
          'new class { static { debugger; } }(); }, [1])) ' +
          '{ (() => loopVar)(); }',
    });
    await Protocol.Debugger.resume();
    await pauseEval;

    const closureEval =
        Protocol.Runtime.evaluate({expression: 'debugEvalClosure()'});
    const {params: {callFrames: closureFrames}} =
        await Protocol.Debugger.oncePaused();
    InspectorTest.log('Scopes inside closure created in debug-evaluate:');
    await logScopeChain(closureFrames[0]);
    await evalOnFrame(closureFrames[0], 'blockVal');
    await Protocol.Debugger.resume();
    await closureEval;

    // Also exercise UnwindToCurrentScopeContext() unwinding an inner
    // CLASS_SCOPE BlockContext across a DebugEvaluateContext boundary.
    const classClosureEval =
        Protocol.Runtime.evaluate({expression: 'debugEvalClassClosure()'});
    const {params: {callFrames: classClosureFrames}} =
        await Protocol.Debugger.oncePaused();
    InspectorTest.log(
        'Caller scopes inside class-block closure created in debug-evaluate:');
    await logScopeChain(classClosureFrames[1]);
    await evalOnFrame(classClosureFrames[1], 'blockVal');
    await Protocol.Debugger.resume();
    await classClosureEval;
  },

  async function testNamedFunctionExprClosure() {
    // Named function expression closure variable (context-allocated).
    const namedEval = Protocol.Runtime.evaluate(
        {expression: 'runNamedFunctionExprClosure()'});
    const {params: {callFrames: namedFrames}} =
        await Protocol.Debugger.oncePaused();
    const namedCaller = namedFrames[1];
    InspectorTest.log(`Caller frame: ${namedCaller.functionName}`);
    await logScopeChain(namedCaller);
    await evalOnFrame(namedCaller, 'typeof NamedExpr');
    await Protocol.Debugger.resume();
    await namedEval;
  },
]);
