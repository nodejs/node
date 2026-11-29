// Flags: --experimental-stream-iter
'use strict';

// return() on a pullSync() or SyncShare.pull() iterator before its first
// next() finishes it without calling the transforms or reading the source.

const common = require('../common');
const assert = require('assert');
const { pullSync, shareSync } = require('stream/iter');

const source = {
  [Symbol.iterator]: common.mustNotCall(),
};
const stateful = { transform: common.mustNotCall() };

for (const iterable of [
  pullSync(source, stateful, common.mustNotCall()),
  shareSync(source).pull(stateful),
]) {
  const it = iterable[Symbol.iterator]();
  assert.deepStrictEqual({ ...it.return() }, { done: true, value: undefined });
  assert.strictEqual(it.next().done, true);
  assert.strictEqual(it.next().done, true);
}
