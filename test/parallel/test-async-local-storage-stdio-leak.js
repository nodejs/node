'use strict';

// Verify that lazily initializing process.stdout, process.stderr, or
// process.stdin inside AsyncLocalStorage.run() does not retain the active
// request store in memory, while still preserving the caller's
// AsyncLocalStorage context for write callbacks.
// Refs: https://github.com/nodejs/node/issues/48651

require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');

// Run each scenario in a fresh child process without loading test/common or
// node:assert before the first stdio access (node:assert loads
// internal/util/colors, which eagerly touches process.stderr).
const childScript = `
'use strict';
const { AsyncLocalStorage } = require('node:async_hooks');
const { setImmediate: setImmediatePromise } = require('node:timers/promises');

const caseName = process.argv[1];

function fail(msg) {
  throw new Error(caseName + ': ' + msg);
}

async function gcUntil(predicate) {
  for (let i = 0; i < 20; i++) {
    await setImmediatePromise();
    global.gc();
    if (predicate()) return;
  }
  fail('AsyncLocalStorage store was not garbage collected');
}

function runSingleAccess(als1, als2) {
  const obj = {};
  const store1 = { obj };
  const store2 = { tag: caseName };
  const ref1 = new WeakRef(store1);
  const ref2 = new WeakRef(store2);
  const objRef = new WeakRef(obj);

  als1.run(store1, () => {
    als2.run(store2, () => {
      switch (caseName) {
        case 'cold-console-log':
        case 'warm-string-then-object':
          console.log(als1.getStore().obj);
          break;
        case 'cold-console-error':
          console.error(als1.getStore().obj);
          break;
        case 'touch-stdout':
          if (!process.stdout) fail('missing stdout');
          break;
        case 'touch-stderr':
          if (!process.stderr) fail('missing stderr');
          break;
        case 'touch-stdin':
          if (!process.stdin) fail('missing stdin');
          break;
        default:
          fail('unknown case');
      }
      if (als1.getStore() !== ref1.deref()) fail('als1 store not preserved');
      if (als2.getStore() !== ref2.deref()) fail('als2 store not preserved');
    });
  });

  return { ref1, ref2, objRef };
}

function writeWithContext(als1, als2, streamName, id) {
  const store1 = { id };
  const store2 = { id: id + 100 };
  const ref1 = new WeakRef(store1);
  const ref2 = new WeakRef(store2);

  const done = new Promise((resolve, reject) => {
    als1.run(store1, () => {
      als2.run(store2, () => {
        process[streamName].write(streamName + '-' + id + '\\n', (err) => {
          if (err) return reject(err);
          if (als1.getStore()?.id !== id) {
            return reject(new Error(streamName + ' als1 mismatch for ' + id));
          }
          if (als2.getStore()?.id !== id + 100) {
            return reject(new Error(streamName + ' als2 mismatch for ' + id));
          }
          resolve();
        });
        if (als1.getStore() !== ref1.deref()) {
          reject(new Error(streamName + ' sync als1 mismatch'));
        }
        if (als2.getStore() !== ref2.deref()) {
          reject(new Error(streamName + ' sync als2 mismatch'));
        }
      });
    });
  });

  return { ref1, ref2, done };
}

(async () => {
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();

  if (caseName === 'warm-string-then-object') {
    // Takes the single-string fast path and initializes stdout outside ALS
    // without loading internal/util/colors (which lazily reads process.stderr).
    console.log('outer');
    await setImmediatePromise();
  }

  if (caseName === 'write-callbacks') {
    const refs = [];
    for (let i = 0; i < 4; i++) {
      const out = writeWithContext(als1, als2, 'stdout', i);
      refs.push(out.ref1, out.ref2);
      await out.done;

      const err = writeWithContext(als1, als2, 'stderr', i);
      refs.push(err.ref1, err.ref2);
      await err.done;
    }
    await gcUntil(() => refs.every((r) => r.deref() === undefined));
    return;
  }

  const { ref1, ref2, objRef } = runSingleAccess(als1, als2);
  // The coverage inspector retains console arguments independently of ALS.
  if (process.env.NODE_V8_COVERAGE && process.features.inspector) {
    require('node:inspector').console.clear();
  }
  await setImmediatePromise();
  if (caseName === 'cold-console-log' || caseName === 'warm-string-then-object') {
    await new Promise((resolve) => process.stdout.write('', resolve));
  } else if (caseName === 'cold-console-error') {
    await new Promise((resolve) => process.stderr.write('', resolve));
  }

  await gcUntil(
    () => ref1.deref() === undefined &&
      ref2.deref() === undefined &&
      objRef.deref() === undefined,
  );
})().catch((err) => {
  process._rawDebug(err.stack || String(err));
  process.exitCode = 1;
});
`;

const pipeCases = [
  'cold-console-log',
  'warm-string-then-object',
  'cold-console-error',
  'touch-stdout',
  'touch-stderr',
  'touch-stdin',
  'write-callbacks',
];

for (const caseName of pipeCases) {
  const res = spawnSync(
    process.execPath,
    ['--expose-gc', '-e', childScript, '--', caseName],
    { stdio: ['pipe', 'pipe', 'pipe'], encoding: 'utf8' },
  );
  assert.strictEqual(
    res.status,
    0,
    `case ${caseName} failed with status ${res.status}:\n${res.stderr}`,
  );
  assert.strictEqual(res.signal, null);
}

// Also test warm-string-then-object when stdout is redirected to a file
// (SyncWriteStream) while stderr remains a pipe (initialized via
// internal/util/colors on first object log).
tmpdir.refresh();
const outFile = tmpdir.resolve('stdout.log');
const fd = fs.openSync(outFile, 'w');
try {
  const res = spawnSync(
    process.execPath,
    ['--expose-gc', '-e', childScript, '--', 'warm-string-then-object'],
    { stdio: ['pipe', fd, 'pipe'], encoding: 'utf8' },
  );
  assert.strictEqual(
    res.status,
    0,
    `file-stdout warm-string-then-object failed with status ${res.status}:\n${res.stderr}`,
  );
  assert.strictEqual(res.signal, null);
} finally {
  fs.closeSync(fd);
}
