// Flags: --experimental-fileapi --experimental-web-worker --expose-internals
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { createHook } = require('node:async_hooks');
const { openAsBlob, unlinkSync, writeFileSync } = require('node:fs');
const { kHandle } = require('internal/blob');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const data = Buffer.alloc(2 * 65536 + 97);
for (let i = 0; i < data.length; i++) {
  data[i] = i % 251;
}

(async () => {
  const path = tmpdir.resolve('data');
  writeFileSync(path, data);
  const blob = await openAsBlob(path, { type: 'application/octet-stream' });
  const sync = new FileReaderSync();

  let asyncReads = 0;
  const hook = createHook({
    init(id, type) {
      if (type === 'FSREQCALLBACK') asyncReads++;
    },
  });
  hook.enable();
  const bytes = sync.readAsArrayBuffer(blob);
  hook.disable();
  assert.strictEqual(asyncReads, 0);
  assert.deepStrictEqual(Buffer.from(bytes), data);
  assert.strictEqual(sync.readAsText(blob), data.toString('utf8'));
  assert.strictEqual(sync.readAsBinaryString(blob), data.toString('latin1'));
  assert.strictEqual(sync.readAsDataURL(blob),
                     `data:application/octet-stream;base64,${data.toString('base64')}`);

  const slice = blob.slice(65530, 131080);
  const slicedData = data.subarray(65530, 131080);
  assert.deepStrictEqual(Buffer.from(sync.readAsArrayBuffer(slice)), slicedData);
  assert.deepStrictEqual(Buffer.from(sync.readAsArrayBuffer(slice.slice(3, -2))),
                         slicedData.subarray(3, -2));

  const combined = new Blob(['before', slice, 'between', blob, 'after']);
  const combinedData = Buffer.concat([
    Buffer.from('before'), slicedData, Buffer.from('between'), data, Buffer.from('after'),
  ]);
  assert.deepStrictEqual(Buffer.from(sync.readAsArrayBuffer(combined)), combinedData);
  assert.deepStrictEqual(Buffer.from(sync.readAsArrayBuffer(combined.slice(4, -3))),
                         combinedData.subarray(4, -3));
  assert.deepStrictEqual(Buffer.from(new FileReaderSync().readAsArrayBuffer(blob)), data);
  assert.deepStrictEqual(Buffer.from(await blob.arrayBuffer()), data);

  // The same native reader must share its cursor between sync and async pulls.
  const reader = blob[kHandle].getReader();
  const chunks = [];
  function collect(status, buffer) {
    assert.ok(status === 0 || status === 1);
    if (buffer !== undefined) chunks.push(Buffer.from(buffer));
  }

  function pullSync() {
    let status;
    reader.pull((value, buffer) => {
      status = value;
      collect(value, buffer);
    }, true);
    assert.notStrictEqual(status, undefined);
    return status;
  }
  assert.strictEqual(pullSync(), 1);
  await new Promise((resolve) => {
    reader.pull((status, buffer) => {
      collect(status, buffer);
      // Let the async stream finish its callback before switching modes.
      setImmediate(resolve);
    });
  });
  while (true) {
    if (pullSync() === 0) break;
  }
  assert.deepStrictEqual(Buffer.concat(chunks), data);

  const emptyPath = tmpdir.resolve('empty');
  writeFileSync(emptyPath, '');
  const empty = await openAsBlob(emptyPath);
  assert.strictEqual(sync.readAsText(empty), '');
  assert.strictEqual(sync.readAsBinaryString(empty), '');
  assert.strictEqual(sync.readAsArrayBuffer(empty).byteLength, 0);
  assert.strictEqual(sync.readAsDataURL(empty), 'data:;base64,');

  const changedPath = tmpdir.resolve('changed');
  writeFileSync(changedPath, 'original');
  const changed = await openAsBlob(changedPath);
  writeFileSync(changedPath, 'changed size');

  const removedPath = tmpdir.resolve('removed');
  writeFileSync(removedPath, 'original');
  const removed = await openAsBlob(removedPath);
  unlinkSync(removedPath);
  for (const method of [
    'readAsText', 'readAsBinaryString', 'readAsArrayBuffer', 'readAsDataURL',
  ]) {
    assert.throws(() => sync[method](changed), { name: 'NotReadableError' });
    assert.throws(() => sync[method](removed), { name: 'NotFoundError' });
  }

  if (common.hasCrypto) {
    // Web Workers also consume Blob URLs through getBlobDataSync().
    const scriptPath = tmpdir.resolve('worker.js');
    writeFileSync(scriptPath, "postMessage('file source'); close();");
    const script = await openAsBlob(scriptPath, { type: 'text/javascript' });
    const url = URL.createObjectURL(script);
    const worker = new Worker(url);
    URL.revokeObjectURL(url);
    await new Promise((resolve, reject) => {
      worker.onmessage = common.mustCall(({ data }) => {
        assert.strictEqual(data, 'file source');
        resolve();
      });
      worker.onerror = reject;
    });
  }
})().then(common.mustCall());
