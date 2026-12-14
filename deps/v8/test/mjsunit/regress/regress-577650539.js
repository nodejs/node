// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --harmony-shadow-realm

// 1. Normal ShadowRealm error copying when the thrown Error has a
// JSWrappedFunction on its prototype chain.
(function TestNormalShadowRealmThrowWithWrappedFunctionProto() {
  const sr = new ShadowRealm();
  const wf = sr.evaluate('function innerFn() {}; innerFn');
  sr.evaluate('Error.prepareStackTrace = () => "custom stack";');
  const throwInRealm = sr.evaluate(`
    (proto) => {
      const err = new Error("sample message");
      Object.setPrototypeOf(err, proto);
      throw err;
    }
  `);
  assertThrows(() => throwInRealm(wf), TypeError);
})();

// 2. Suppressed internal RangeError near the stack limit during
// side-effect-free error formatting across GetDataProperty and
// NoSideEffectsToMaybeString.
(function TestSuppressedExceptionsInNoSideEffectsFormatting() {
  const sr = new ShadowRealm();
  const wf = sr.evaluate('function innerFn() {}; innerFn');
  sr.evaluate('Error.prepareStackTrace = () => "formatted";');

  // Verify at normal stack depth that formatting a plain object with
  // constructor = wf reaches JSWrappedFunction::GetName(..., kDontThrow) in
  // Object::NoSideEffectsToMaybeString.
  assertThrows(
      () => RegExp.prototype.exec.call({constructor: wf}),
      TypeError,
      /#<innerFn>/);

  // Build an alternating JSWrappedFunction <-> JSBoundFunction chain so C++
  // recursion in JSWrappedFunction::GetName(..., kDontThrow) overflows the C++
  // stack limit while JS still has enough headroom to enter the builtin.
  const bindInRealm = sr.evaluate('(fn) => fn.bind(null)');
  let deepWf = wf;
  for (let i = 0; i < 60; i++) {
    deepWf = bindInRealm(deepWf.bind(null));
  }
  // Preallocate receivers before exhausting the stack so unwinding does not
  // execute CreateObjectLiteral's DeepWalk stack check before entering the
  // builtin (in unoptimized full-debug builds, DeepWalk overflows across dozens
  // of unwound JS frames).
  const receiverWithDeepWf = {constructor: deepWf};
  assertThrows(
      () => RegExp.prototype.exec.call(receiverWithDeepWf),
      TypeError,
      /#<bound /);

  const errorWithDeepWfProto = new Error('msg');
  Object.setPrototypeOf(errorWithDeepWfProto, deepWf);
  assertThrows(
      () => RegExp.prototype.exec.call(errorWithDeepWfProto),
      TypeError,
      /(?:bound )+innerFn: msg/);

  const throwWithProto = sr.evaluate(`
    (proto) => {
      const err = new Error("msg");
      Object.setPrototypeOf(err, proto);
      throw err;
    }
  `);

  const protoErrors = [];
  const ctorErrors = [];
  const errorProtoErrors = [];
  const kMinUnwindFrames = 25;
  const kMaxUnwindFrames = 200;
  let unwindFrames = 0;
  function exhaustStackAndTest() {
    try {
      exhaustStackAndTest();
    } catch (e) {
      if (!(e instanceof RangeError)) throw e;
    }
    if (++unwindFrames > kMinUnwindFrames &&
        protoErrors.length > 0 &&
        ctorErrors.length > 0 &&
        errorProtoErrors.length > 0) {
      return;
    }
    if (unwindFrames > kMaxUnwindFrames) return;
    try {
      throwWithProto(wf);
      protoErrors.push('did not throw');
    } catch (err) {
      if (!(err instanceof RangeError)) {
        protoErrors.push(err);
      }
    }
    try {
      RegExp.prototype.exec.call(receiverWithDeepWf);
      ctorErrors.push('did not throw');
    } catch (err) {
      if (!(err instanceof RangeError)) {
        ctorErrors.push(err);
      }
    }
    try {
      RegExp.prototype.exec.call(errorWithDeepWfProto);
      errorProtoErrors.push('did not throw');
    } catch (err) {
      if (!(err instanceof RangeError)) {
        errorProtoErrors.push(err);
      }
    }
  }
  exhaustStackAndTest();

  // Run all assertions at normal stack depth so helper calls/RegExp compilation
  // cannot overflow the stack or be swallowed by outer recursive frames.
  assertTrue(protoErrors.length > 0);
  for (const err of protoErrors) {
    assertInstanceof(err, TypeError);
  }
  assertTrue(ctorErrors.length > 0);
  for (const err of ctorErrors) {
    assertInstanceof(err, TypeError);
    // Native builds hit StackLimitCheck::HasOverflowed() in C++ and fall back
    // to "[object Object]", whereas simulator/sanitizer builds keep separate or
    // larger C++ stack headroom and format "#<bound ...>".
    assertMatches(/#<(?:bound )+innerFn>|\[object Object\]/, err.message);
  }
  assertTrue(errorProtoErrors.length > 0);
  for (const err of errorProtoErrors) {
    assertInstanceof(err, TypeError);
    // Native builds suppress the internal RangeError thrown by
    // JSWrappedFunction::GetName(..., kThrowOnError) inside GetDataProperty and
    // format just "msg", whereas simulator/sanitizer builds format the full
    // "<name>: msg".
    assertMatches(
        /incompatible receiver (?:(?:bound )+innerFn: )?msg$/, err.message);
  }
})();

// 3. Pending termination requests across all ShadowRealm error-copying and
// stack-formatting paths (tested in isolated Workers so every case runs).
if (typeof Worker !== 'undefined') {
  function assertWorkerTerminates(body) {
    const w = new Worker(`
      (${body})();
      (() => { postMessage("survived"); })();
    `, {type: 'string'});
    assertEquals(undefined, w.getMessage());
    w.terminate();
  }

  // 3a. Runtime_ShadowRealmThrow + GetDataProperty(WrappedFunctionName) with
  // pending termination before Error.prepareStackTrace.
  assertWorkerTerminates(function() {
    const sr = new ShadowRealm();
    const wf = sr.evaluate('() => {}');
    sr.evaluate('Error.prepareStackTrace = () => "formatted";');
    const run = sr.evaluate(`
      (proto, terminate) => {
        const err = new Error("sample message");
        Object.setPrototypeOf(err, proto);
        terminate();
        throw err;
      }
    `);
    try {
      run(wf, () => d8.terminate());
    } catch (e) {
    }
  });

  // 3b. ShadowRealm.prototype.evaluate + GetDataProperty(WrappedFunctionName)
  // with pending termination before Error.prepareStackTrace.
  assertWorkerTerminates(function() {
    const sr = new ShadowRealm();
    const install = sr.evaluate(`
      (terminate) => {
        globalThis.terminate = terminate;
        Error.prepareStackTrace = () => "formatted";
      }
    `);
    install(() => d8.terminate());
    try {
      sr.evaluate(`
        const outerSr = new ShadowRealm();
        const wf = outerSr.evaluate('() => {}');
        const err = new Error("sample message");
        Object.setPrototypeOf(err, wf);
        terminate();
        throw err;
      `);
    } catch (e) {
    }
  });

  // 3c. Direct JSWrappedFunction::GetName(..., kDontThrow) call in
  // NoSideEffectsToMaybeString (formatting a plain {constructor: wf} in the
  // same realm so Object.prototype.toString matches isolate->object_to_string).
  assertWorkerTerminates(function() {
    const sr = new ShadowRealm();
    const wf = sr.evaluate('function innerFn() {}; innerFn');
    const obj = {constructor: wf};
    d8.terminate();
    try {
      RegExp.prototype.exec.call(obj);
    } catch (e) {
    }
  });

  // 3d. Termination triggered inside Error.prepareStackTrace during
  // ThrowShadowRealmTypeErrorCopy must not be swallowed into a TypeError.
  assertWorkerTerminates(function() {
    const sr = new ShadowRealm();
    const setup = sr.evaluate(`
      (terminate) => {
        Error.prepareStackTrace = () => {
          terminate();
          (() => {})();
        };
        return () => { throw new Error("boom"); };
      }
    `);
    const run = setup(() => d8.terminate());
    try {
      run();
    } catch (e) {
    }
  });

  // 3e. Termination triggered during default FormatStackTrace (AppendErrorString)
  // inside ThrowShadowRealmTypeErrorCopy must not be swallowed.
  assertWorkerTerminates(function() {
    const sr = new ShadowRealm();
    const setup = sr.evaluate(`
      (terminate) => {
        return () => {
          const err = new Error("boom");
          err.name = {
            toString() {
              terminate();
              (() => {})();
            }
          };
          throw err;
        };
      }
    `);
    const run = setup(() => d8.terminate());
    try {
      run();
    } catch (e) {
    }
  });
}

// 4. Main-thread termination check (also covers --single-threaded variants).
(function TestTerminateOnMainThread() {
  const sr = new ShadowRealm();
  const wf = sr.evaluate('() => {}');
  sr.evaluate('Error.prepareStackTrace = () => "formatted";');
  const run = sr.evaluate(`
    (proto, terminate) => {
      const err = new Error("sample message");
      Object.setPrototypeOf(err, proto);
      terminate();
      throw err;
    }
  `);
  try {
    run(wf, () => d8.terminate());
  } catch (e) {
  }
  (() => {
    assertUnreachable();
  })();
})();
