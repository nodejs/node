// Flags: --experimental-vm-modules --experimental-stream-iter --experimental-fileapi
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('TypeScript is unavailable. Install the documentation dependencies to run this test.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
const declarations = tmpdir.resolve('node.d.ts');
const esm = tmpdir.resolve('app.mts');
const cjs = tmpdir.resolve('app.cts');
fs.writeFileSync(declarations, getBuiltinTypes());
fs.writeFileSync(cjs, `
  exports.a = 1;
  module.exports.b = 2;
  require('./package.json').version;
  const path: string = require('node:path').join('a', 'b');
  // @ts-expect-error Built-in modules retain their own signatures.
  require('node:path').join('a', 42);
`);
fs.writeFileSync(esm, `
  import { open, mkdtempDisposable } from 'node:fs/promises';
  import { resolve4, resolveMx, Resolver } from 'node:dns/promises';
  import { parse, resolve, Url } from 'node:url';
  import { SourceTextModule } from 'node:vm';
  import { test } from 'node:test';
  import { debuglog } from 'node:util';
  import { locks } from 'node:worker_threads';
  import { gzip } from 'node:zlib';
  const file = await open('x');
  const { bytesRead, buffer } = await file.read();
  const bytes: number = bytesRead;
  const data: Buffer = buffer;
  const input = new Uint16Array(2);
  const view: Uint16Array = (await file.read(input)).buffer;
  const alias: Uint16Array = (await file.read({ buffer: input })).buffer;
  const written: Uint16Array = (await file.write(input)).buffer;
  const vectors: Uint16Array[] = (await file.readv([input])).buffers;
  const count: number = (await file.writev([input])).bytesWritten;
  const text: string = (await file.write('abc')).buffer;
  // @ts-expect-error The returned view has the same type as the input.
  const wrong: Uint8Array = (await file.read(input)).buffer;
  await using dir = await mkdtempDisposable('temp-');
  await dir.remove();
  const href: string = parse('http://example.org').href;
  const resolved: string = resolve(href, 'test');
  // @ts-expect-error A freshly constructed legacy Url has no href.
  new Url().href.length;
  const width: number = (process.stdout.columns ?? 80) - 10;
  if (process.stdout.isTTY) {
    const columns: number = process.stdout.columns;
    process.stdout.getWindowSize();
  }
  if (process.stdin.isTTY) process.stdin.setRawMode(true);
  // @ts-expect-error stdout can be redirected to a pipe or file.
  process.stdout.columns - 10;
  new Blob([]).size.toFixed();
  const contents: Uint8Array = await new Blob([]).bytes();
  const reader = new FileReader();
  const empty: 0 = FileReader.EMPTY;
  reader.onprogress = (event) => event.loaded.toFixed();
  reader.readAsText(new Blob());
  // @ts-expect-error The read may be pending or have returned binary data.
  reader.result.trim();
  const blobText: string = new FileReaderSync().readAsText(new Blob());
  const decoded: Uint8Array<ArrayBuffer> = Uint8Array.fromHex('6162');
  const host: string = (await resolveMx('example.org'))[0].exchange;
  const addresses: string[] = await resolve4(host);
  const ttl: number = (await new Resolver().resolve6(host, { ttl: true }))[0].ttl;
  const specifier: string = new SourceTextModule('').moduleRequests[0].specifier;
  new SourceTextModule('', { initializeImportMeta(meta, module) {
    meta.source = module.identifier;
  } });
  const enabled: boolean = debuglog('example').enabled;
  // @ts-expect-error The enabled property is on the returned function.
  debuglog();
  const name: string = await locks.request('resource', async (lock) => lock.name);
  test('context', async (t) => {
    const value: number = await t.waitFor(() => Promise.resolve(42));
    t.assert.strictEqual(value, 42);
    t.assert.callCount(t.mock.fn(), 0);
    const proxy = t.mock.property({ count: 1, label: 'test' }, 'count', 'two');
    const updated: string = proxy.count;
    const label: string = proxy.label;
    proxy.mock.restore();
    // @ts-expect-error The assertion is nested under t.assert.
    t.callCount(t.mock.fn(), 0);
  });
  gzip('text', (error, data) => {
    if (error) throw error;
    const result: Buffer = data;
    // @ts-expect-error No engine is included without info.
    data.engine;
  });
  gzip('text', { info: true }, (error, result) => {
    if (error) throw error;
    const data: Buffer = result.buffer;
    result.engine.close();
  });
`);
if (common.hasCrypto) {
  fs.appendFileSync(esm, `
    import * as http2 from 'node:http2';
    import { randomBytes } from 'node:crypto';
    const random: Buffer = randomBytes(16);
    const asyncResult: void = randomBytes(16, (err, buffer) => buffer.toString('hex'));
    const key = await crypto.subtle.generateKey({ name: 'AES-GCM', length: 256 }, true, ['encrypt']);
    await crypto.subtle.encrypt({ name: 'AES-GCM', iv: new Uint8Array(12) }, key, new Uint8Array(1));
    const pair = await crypto.subtle.generateKey('Ed25519', true, ['sign', 'verify']);
    const privateKey: CryptoKey = pair.privateKey;
    // @ts-expect-error The algorithm name is required.
    crypto.subtle.encrypt({ nme: 'typo' }, key, new Uint8Array(1));
    // @ts-expect-error A dictionary has no runtime constructor.
    new (await import('node:crypto')).AeadParams();
    http2.createServer({ settings: { enablePush: false } }).on('stream', (stream, headers) => {
      const target: string | undefined = headers[':path'];
      stream.respond({ ':status': 200 });
    });
    http2.createServer((req, res) => {
      res.end(req.url);
      // @ts-expect-error The request is not the response.
      req.end();
    });
    // @ts-expect-error enablePush must be a boolean.
    http2.getPackedSettings({ enablePush: 'yes' });
  `);
}

const options = {
  strict: true,
  noEmit: true,
  types: [],
  lib: ['lib.esnext.d.ts'],
  target: ts.ScriptTarget.ESNext,
  module: ts.ModuleKind.NodeNext,
};
const program = ts.createProgram([declarations, esm, cjs], options);
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));

// The default libraries include importScripts, but only lib.webworker
// supplies its own FileReaderSync. Both configurations must preserve its types.
const reader = tmpdir.resolve('reader.mts');
fs.writeFileSync(reader, `
  const text = new FileReaderSync().readAsText(new Blob([]));
  text.trim();
  // @ts-expect-error readAsText returns a string.
  text.toFixed();
`);
for (const lib of [undefined, ['lib.esnext.d.ts', 'lib.webworker.d.ts']]) {
  const readerOptions = { ...options, lib };
  const readerProgram = ts.createProgram([declarations, reader], readerOptions);
  const errors = ts.getPreEmitDiagnostics(readerProgram);
  assert.strictEqual(errors.length, 0, ts.formatDiagnostics(errors, ts.createCompilerHost(readerOptions)));
}
