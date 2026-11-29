// Flags: --experimental-stream-iter
'use strict';

// A value whose toStreamable or toAsyncStreamable conversion returns itself
// (or a cycle of such values) fails with a RangeError instead of exhausting
// the stack.

const common = require('../common');
const assert = require('assert');
const {
  from, fromSync, pull, text, textSync, toStreamable, toAsyncStreamable,
} = require('stream/iter');

const kError = { name: 'RangeError', code: 'ERR_INVALID_ARG_VALUE' };

const selfSync = { [toStreamable]() { return this; } };
const selfAsync = { [toAsyncStreamable]() { return this; } };
const selfAsyncPromise = {
  [toAsyncStreamable]() { return Promise.resolve(this); },
};
const cycleA = { [toStreamable]() { return cycleB; } };
const cycleB = { [toAsyncStreamable]() { return cycleA; } };

function chain(depth, leaf) {
  let value = leaf;
  for (let i = 0; i < depth; i++) {
    const next = value;
    value = { [toStreamable]() { return next; } };
  }
  return value;
}

async function testFrom() {
  for (const value of [selfSync, selfAsync, selfAsyncPromise, cycleA]) {
    await assert.rejects(async () => text(from(value)), kError);
    // Nested in an async source.
    await assert.rejects(text(from((async function*() { yield value; })())),
                         kError);
  }
  // Nested in a sync source (toAsyncStreamable is not allowed there).
  await assert.rejects(text(from([selfSync])), kError);
}

function testFromSync() {
  assert.throws(() => fromSync(selfSync), kError);
  assert.throws(() => textSync(fromSync([selfSync])), kError);
  assert.throws(() => textSync(fromSync([[selfSync]])), kError);
}

async function testLongChains() {
  // A long but finite chain of conversions is fine.
  assert.strictEqual(textSync(fromSync(chain(100, 'ok'))), 'ok');
  assert.strictEqual(await text(from(chain(100, 'ok'))), 'ok');
  assert.strictEqual(await text(from([chain(100, 'ok')])), 'ok');
  assert.throws(() => fromSync(chain(101, 'ok')), kError);
  // Depth is counted along a path, not across siblings.
  const values = [];
  for (let i = 0; i < 200; i++) values.push(chain(50, 'x'));
  assert.strictEqual(textSync(fromSync(values)), 'x'.repeat(200));
  assert.strictEqual(await text(from(values)), 'x'.repeat(200));
}

async function testTransformOutput() {
  // The error is reported through the pipeline.
  await assert.rejects(text(pull(from('a'), () => [selfSync])), (error) => {
    return error instanceof RangeError || error instanceof TypeError;
  });
}

// No "Exception in PromiseRejectCallback" or similar noise is printed.
function testNoNoise() {
  const { spawnSync } = require('child_process');
  const child = spawnSync(process.execPath, [
    '--experimental-stream-iter', '--no-warnings', '-e', `
      const { from, text, toStreamable } = require('stream/iter');
      const value = { [toStreamable]() { return this; } };
      text(from((async function*() { yield value; })())).catch((error) => {
        console.log(error.name);
      });
    `]);
  assert.strictEqual(child.stderr.toString(), '');
  assert.strictEqual(child.stdout.toString(), 'RangeError\n');
  assert.strictEqual(child.status, 0);
}

testNoNoise();
testFromSync();
Promise.all([
  testFrom(),
  testLongChains(),
  testTransformOutput(),
]).then(common.mustCall());
