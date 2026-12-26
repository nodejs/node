'use strict';

const { mustCall } = require('../common');
const assert = require('assert');
const fixtures = require('../common/fixtures');
const { execFile } = require('child_process');

{
  // Verify execFile forwards killSignal when aborted via AbortSignal.
  const ac = new AbortController();
  const cp = execFile(
    process.execPath,
    [fixtures.path('child-process-stay-alive-forever.js')],
    { signal: ac.signal, killSignal: 'SIGKILL' },
    mustCall((err) => {
      assert.strictEqual(err.name, 'AbortError');
    }),
  );
  cp.on('spawn', mustCall(() => ac.abort()));
  cp.on('close', mustCall((code, signal) => {
    assert.strictEqual(code, null);
    assert.strictEqual(signal, 'SIGKILL');
  }));
}

{
  // Verify already-aborted signal honors killSignal in execFile.
  const signal = AbortSignal.abort();
  const cp = execFile(
    process.execPath,
    [fixtures.path('child-process-stay-alive-forever.js')],
    { signal, killSignal: 'SIGKILL' },
    mustCall((err) => {
      assert.strictEqual(err.name, 'AbortError');
    }),
  );
  cp.on('close', mustCall((code, killSignal) => {
    assert.strictEqual(code, null);
    assert.strictEqual(killSignal, 'SIGKILL');
  }));
}
