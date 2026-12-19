// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Capture a JSMessageObject synchronously (outside microtasks, which run under
// a non-capturing TryCatch). Calling g.next() later restores pending_message_
// and rethrows the captured Error.
function* makeThrower() {
  try {
    throw new Error('boom');
  } finally {
    yield;
  }
}
const g = makeThrower();
g.next();

let resolveSuspend;
const suspendPromise = new Promise(r => { resolveSuspend = r; });

const builder = new WasmModuleBuilder();
const suspendImport = builder.addImport('m', 'suspend', kSig_v_v);
const rethrowImport = builder.addImport('m', 'rethrow', kSig_v_v);
builder.addFunction('main', kSig_v_v)
    .addBody([
      kExprCallFunction, suspendImport,
      kExprCallFunction, rethrowImport,
    ])
    .exportFunc();

const instance = builder.instantiate({
  m: {
    suspend: new WebAssembly.Suspending(() => suspendPromise),
    rethrow() { g.next(); },
  },
});

const promising = WebAssembly.promising(instance.exports.main);
// Suspend and attach a rejection handler so RejectPromise takes the fast path
// (promise.HasHandler() == true) instead of Runtime_RejectPromise.
assertPromiseResult(
    promising(),
    () => assertUnreachable('expected rejection'),
    e => assertEquals('boom', e.message));

// Prepare an AsyncDisposableStack whose first (LIFO) defer throws synchronously
// and whose second defer suspends on disposePromise. When disposePromise
// resolves, JSDisposableStackBase::DisposeResources calls 2-arg
// Isolate::ReThrow(error, message), which checks DCHECK(!has_pending_message()).
let resolveDispose;
const disposePromise = new Promise(r => { resolveDispose = r; });
const stack = new AsyncDisposableStack();
stack.defer(() => disposePromise);
stack.defer(() => { throw new Error('first'); });
assertPromiseResult(
    stack.disposeAsync(),
    () => assertUnreachable('expected rejection'),
    e => assertEquals('first', e.message));

// Resume the suspended JSPI stack (throws with a non-hole pending_message_,
// caught by StackFrame::WASM_JSPI -> RejectPromise fast path), then resolve
// disposePromise in the same microtask checkpoint.
resolveSuspend();
resolveDispose();
