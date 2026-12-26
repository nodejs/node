'use strict';

const common = require('../common');

// Tests blockList.replace().

const assert = require('assert');
const { BlockList } = require('net');
const { Worker } = require('worker_threads');

{
  const blockList = new BlockList();
  blockList.addAddress('1.1.1.1');
  blockList.addCIDR('10.0.0.0/8');
  blockList.addRange('2.2.2.2', '2.2.2.9');

  const other = new BlockList();
  other.addAddress('3.3.3.3');
  other.addCIDRs(['10.0.0.0/9', '2001:db8::/32']);
  other.addRange('4.4.4.4', '4.4.4.9');
  const { rules } = other;

  assert.strictEqual(blockList.replace(other), undefined);
  assert.deepStrictEqual(blockList.rules, rules);
  assert.strictEqual(blockList.check('1.1.1.1'), false);
  assert.strictEqual(blockList.check('10.200.0.0'), false);
  assert.strictEqual(blockList.check('10.0.0.0'), true);
  assert.strictEqual(blockList.check('3.3.3.3'), true);
  assert.strictEqual(blockList.check('4.4.4.5'), true);

  // The rules are a copy.
  other.clear();
  assert.deepStrictEqual(blockList.rules, rules);
  blockList.addCIDR('5.5.5.0/24');
  assert.strictEqual(blockList.rules[1], 'Subnet: IPv4 5.5.5.0/24');
  assert.strictEqual(blockList.removeCIDR('10.0.0.0/9'), true);
  assert.strictEqual(blockList.check('10.0.0.0'), false);
  assert.strictEqual(other.size, 0);

  // A list can replace its rules with its own.
  const before = blockList.rules;
  blockList.replace(blockList);
  blockList.replace(structuredClone(blockList));
  assert.deepStrictEqual(blockList.rules, before);

  blockList.replace(new BlockList());
  assert.strictEqual(blockList.size, 0);

  for (const value of [undefined, null, {}, [], '1.1.1.1', ['1.1.1.1']])
    assert.throws(() => blockList.replace(value), { code: 'ERR_INVALID_ARG_TYPE' });
}

// Another thread never sees a list that is empty or incomplete.
{
  const blockList = new BlockList();
  const lists = [8, 9].map((prefix) => {
    const list = new BlockList();
    list.addAddress('1.1.1.1');
    list.addCIDR(`10.0.0.0/${prefix}`);
    return list;
  });
  blockList.replace(lists[0]);

  const done = new Int32Array(new SharedArrayBuffer(4));
  const checks = new Int32Array(new SharedArrayBuffer(4));
  const worker = new Worker(`
    const { workerData: { blockList, done, checks }, parentPort } = require('worker_threads');
    let missed = 0;
    do {
      if (!blockList.check('1.1.1.1') || !blockList.check('10.0.0.1')) missed++;
      if (Atomics.add(checks, 0, 1) === 0) parentPort.postMessage('ready');
    } while (Atomics.load(done, 0) === 0);
    parentPort.postMessage({ missed });
  `, { eval: true, workerData: { blockList, done, checks } });
  worker.once('message', common.mustCall((message) => {
    assert.strictEqual(message, 'ready');
    // Go on until the worker has also checked the list many times meanwhile.
    for (let i = 0; i < 2000 || Atomics.load(checks, 0) < 1000; i++)
      blockList.replace(lists[i % 2]);
    worker.once('message', common.mustCall(({ missed }) => {
      assert.strictEqual(missed, 0);
    }));
    Atomics.store(done, 0, 1);
  }));
}
