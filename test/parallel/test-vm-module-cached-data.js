'use strict';

// Flags: --experimental-vm-modules

const common = require('../common');

const assert = require('assert');
const { SourceTextModule, SyntheticModule, createContext } = require('vm');

{
  const m = new SourceTextModule('const a = 1');
  const cachedData = m.createCachedData();

  new SourceTextModule('const a = 1', { cachedData });

  // V8 does not consume code caches while collecting coverage, so it does not
  // reject them either.
  if (!process.env.NODE_V8_COVERAGE) {
    assert.throws(() => {
      new SourceTextModule('differentSource', { cachedData });
    }, {
      code: 'ERR_VM_MODULE_CACHED_DATA_REJECTED',
    });
  }
}

// A code cache that is created after evaluation is accepted by a new module
// in another context.
(async () => {
  const source = 'export function add(a, b) { return a + b; }\n' +
                 'export const sum = add(1, 2);\n' +
                 'export function double(n) { return n * 2; }\n';
  const m = new SourceTextModule(source);
  await m.link(common.mustNotCall());
  await m.evaluate();
  assert.strictEqual(m.status, 'evaluated');
  // V8 compiles double() here, after the evaluation.
  assert.strictEqual(m.namespace.double(2), 4);
  const cachedData = m.createCachedData();
  assert(cachedData.length > 0);

  const m2 = new SourceTextModule(source, {
    context: createContext(),
    cachedData,
  });
  await m2.link(common.mustNotCall());
  await m2.evaluate();
  assert.strictEqual(m2.namespace.sum, 3);
  assert.strictEqual(m2.namespace.add(2, 3), 5);
  assert.strictEqual(m2.namespace.double(3), 6);
})().then(common.mustCall());

// A code cache can be created while a top-level await is pending.
(async () => {
  const { promise, resolve } = Promise.withResolvers();
  const source = 'export function later() { return 42; }\n' +
                 'await pending;\n';
  const m = new SourceTextModule(source, {
    context: createContext({ pending: promise }),
  });
  await m.link(common.mustNotCall());
  const evaluation = m.evaluate();
  // V8 reports a pending top-level await as evaluated
  assert.strictEqual(m.status, 'evaluated');
  const cachedData = m.createCachedData();
  assert(cachedData.length > 0);
  resolve();
  await evaluation;

  const m2 = new SourceTextModule(source, {
    context: createContext({ pending: Promise.resolve() }),
    cachedData,
  });
  await m2.link(common.mustNotCall());
  await m2.evaluate();
  assert.strictEqual(m2.namespace.later(), 42);
})().then(common.mustCall());

// A code cache can be created while the module is evaluating.
(async () => {
  const source = 'check();';
  let cachedData;
  const context = createContext({ check: null });
  const m = new SourceTextModule(source, { context });
  context.check = common.mustCall(() => {
    assert.strictEqual(m.status, 'evaluating');
    cachedData = m.createCachedData();
  });
  await m.link(common.mustNotCall());
  await m.evaluate();
  assert(cachedData.length > 0);

  const m2 = new SourceTextModule(source, {
    context: createContext({ check: common.mustCall() }),
    cachedData,
  });
  await m2.link(common.mustNotCall());
  await m2.evaluate();
})().then(common.mustCall());

// A code cache can be created after the evaluation failed.
(async () => {
  const source = 'throw new Error("boom");';
  const m = new SourceTextModule(source);
  await m.link(common.mustNotCall());
  await assert.rejects(m.evaluate(), { message: 'boom' });
  assert.strictEqual(m.status, 'errored');
  const cachedData = m.createCachedData();
  assert(cachedData.length > 0);

  const m2 = new SourceTextModule(source, { cachedData });
  await m2.link(common.mustNotCall());
  await assert.rejects(m2.evaluate(), { message: 'boom' });
})().then(common.mustCall());

// createCachedData() throws if the receiver is not a SourceTextModule.
{
  const { createCachedData } = SourceTextModule.prototype;
  for (const receiver of [new SyntheticModule([], () => {}), {}, null, 1]) {
    assert.throws(() => createCachedData.call(receiver), {
      code: 'ERR_INVALID_THIS',
    });
  }
}
