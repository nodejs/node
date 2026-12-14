// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Checks that restart frame fails for constructor frames and succeeds for surrounding frames.');

session.setupScriptMap();

async function testRejectRestart(description, snippet, ...restartFrameIndices) {
  InspectorTest.log('');
  InspectorTest.log(description);

  const {callFrames, evaluatePromise} =
      await InspectorTest.evaluateAndWaitForPause(snippet);
  for (const restartFrameIndex of restartFrameIndices) {
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, restartFrameIndex, /*quitOnFailure=*/ false);
  }

  Protocol.Debugger.resume();
  const {result: {result: {value}}} = await evaluatePromise;
  InspectorTest.log(`Result: ${value}`);
}

(async () => {
  await Protocol.Debugger.enable();

  await testRejectRestart(
      'Derived constructor extending Number before super() with Smi argument.',
      `
    class DerivedNumber extends Number {
      #method() { return 1; }
      constructor() {
        debugger;
        super(42);
      }
      get() { return this.#method() + this.valueOf(); }
    }
    new DerivedNumber().get();
  `,
      0);

  await testRejectRestart(
      'Derived constructor extending Number after super().', `
    class DerivedAfterSuper extends Number {
      #method() { return 1; }
      constructor() {
        super(42);
        debugger;
      }
      get() { return this.#method() + this.valueOf(); }
    }
    new DerivedAfterSuper().get();
  `,
      0);

  await testRejectRestart(
      'Regular base constructor invoked via super().', `
    function BaseFn(v) {
      debugger;
      this.v = v;
      this.ok = new.target === DerivedFromFn;
    }
    class DerivedFromFn extends BaseFn {
      constructor(v) { super(v); }
    }
    const instFromFn = new DerivedFromFn(11);
    instFromFn.v + ':' + instFromFn.ok;
  `,
      0);

  await testRejectRestart(
      'Base class constructor with private field.', `
    class BaseClass {
      #field = 7;
      constructor() {
        debugger;
      }
      get() { return this.#field; }
    }
    new BaseClass().get();
  `,
      0);

  await testRejectRestart(
      'Ordinary function invoked with new.', `
    function PlainCtor(x) {
      debugger;
      this.x = x;
      this.ok = new.target === PlainCtor;
    }
    const instPlain = new PlainCtor(99);
    instPlain.x + ':' + instPlain.ok;
  `,
      0);

  await testRejectRestart(
      'Ordinary function invoked with Reflect.construct.', `
    function TargetCtor(x) {
      debugger;
      this.x = x;
      this.ok = new.target === NewTarget;
    }
    class NewTarget {}
    const instReflect = Reflect.construct(TargetCtor, [123], NewTarget);
    instReflect.x + ':' + instReflect.ok;
  `,
      0);

  await testRejectRestart(
      'Synthesized default derived constructor and super() base constructor.',
      `
    class SuperBase {
      constructor(v) {
        debugger;
        this.v = v;
      }
    }
    class DefaultDerived extends SuperBase {}
    new DefaultDerived(77).v;
  `,
      0, 1);

  InspectorTest.log('');
  InspectorTest.log('Restarting a caller frame below a constructor succeeds.');
  {
    const snippet = `
      let outerCalls = 0;
      let ctorCalls = 0;
      class DerivedCaller extends Number {
        #m() { return 1; }
        constructor() {
          ctorCalls++;
          if (ctorCalls === 1) debugger;
          super(10);
        }
        get() { return this.#m() + this.valueOf(); }
      }
      function outer() {
        outerCalls++;
        return new DerivedCaller().get();
      }
      [outer(), outerCalls, ctorCalls].join(',');
    `;
    const {callFrames, evaluatePromise} =
        await InspectorTest.evaluateAndWaitForPause(snippet);
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);
    Protocol.Debugger.resume();
    const {result: {result: {value}}} = await evaluatePromise;
    InspectorTest.log(`Result: ${value}`);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Restarting a non-constructor callee above a constructor succeeds.');
  {
    const snippet = `
      let helperCalls = 0;
      let derivedCalls = 0;
      function helper(x) {
        helperCalls++;
        if (helperCalls === 1) debugger;
        return x + 1;
      }
      class DerivedWithCallee extends Number {
        #m() { return 5; }
        constructor() {
          derivedCalls++;
          super(helper(20));
        }
        get() { return this.#m() + this.valueOf(); }
      }
      [new DerivedWithCallee().get(), helperCalls, derivedCalls].join(',');
    `;
    const {callFrames, evaluatePromise} =
        await InspectorTest.evaluateAndWaitForPause(snippet);
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 0);
    Protocol.Debugger.resume();
    const {result: {result: {value}}} = await evaluatePromise;
    InspectorTest.log(`Result: ${value}`);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Restarting a Promise executor inside new Promise() succeeds.');
  {
    const snippet = `
      let execCalls = 0;
      let resolvedValue = 0;
      new Promise(function executor(resolve) {
        execCalls++;
        if (execCalls === 1) debugger;
        resolvedValue = 42;
        resolve(42);
      });
      [resolvedValue, execCalls].join(',');
    `;
    const {callFrames, evaluatePromise} =
        await InspectorTest.evaluateAndWaitForPause(snippet);
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 0);
    Protocol.Debugger.resume();
    const {result: {result: {value}}} = await evaluatePromise;
    InspectorTest.log(`Result: ${value}`);
  }

  InspectorTest.completeTest();
})();
