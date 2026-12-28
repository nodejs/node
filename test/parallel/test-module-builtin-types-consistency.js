// Flags: --expose-internals --experimental-quic --experimental-dtls
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const { getBuiltinAPI } = require('internal/modules/builtin_types');
const fs = require('node:fs');
const path = require('node:path');
const { getBuiltinTypes } = require('node:module');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert } = require('../common/child_process');

const { modules, globals } = getBuiltinAPI();
assert.strictEqual(globals.some((entry) => entry.name === 'EventSource'), typeof EventSource !== 'undefined');
for (const name of ['FileReader', 'FileReaderSync', 'ProgressEvent']) {
  assert.strictEqual(globals.some((entry) => entry.name === name), name in globalThis, name);
}
assert.strictEqual('node:crypto' in modules, !!process.versions.openssl);
assert.strictEqual('node:sqlite' in modules, common.hasSQLite);
assert.strictEqual('node:inspector' in modules, common.hasInspector);
assert.strictEqual('node:quic' in modules, common.hasQuic);
assert.strictEqual('node:dtls' in modules, common.hasDtls);
const readOnly = [];
for (const entry of modules['node:process'].entries) {
  if (entry.kind !== 'property' || entry.owner || entry.className) continue;
  const descriptor = Object.getOwnPropertyDescriptor(process, entry.name);
  if (!descriptor) continue;
  const writable = 'value' in descriptor ? descriptor.writable : descriptor.set !== undefined;
  assert.strictEqual(!!entry.readonly, !writable, entry.signature);
  if (!writable) readOnly.push(entry.name);
}
assert(readOnly.includes('pid'));
assert(!readOnly.includes('title'));

const methods = modules['node:buffer'].entries.filter((entry) =>
  entry.className === 'Buffer' && entry.kind === 'method');
for (const entry of methods) {
  const target = entry.static ? Buffer : Buffer.prototype;
  assert.strictEqual(typeof target[entry.name], 'function', entry.signature);
}
assert.strictEqual(Buffer.from('abc').includes('c', 0, 2, 'utf8'), false);
assert.strictEqual(Buffer.from('abc').indexOf('c', 0, 3), 2);
const flags = ['--experimental-eventsource', '--no-experimental-global-navigator', '--print-types'];
spawnSyncAndAssert(process.execPath, flags, {
  maxBuffer: 4 * 1024 * 1024,
}, {
  stdout(output) {
    assert.doesNotMatch(output, /declare var navigator:|interface Navigator /);
    assert.match(output, /declare var EventSource:/);
  },
});

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check the declarations with TypeScript.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
const declarations = tmpdir.resolve('node.d.ts');
const file = tmpdir.resolve('example.mts');
fs.writeFileSync(declarations, getBuiltinTypes());
fs.writeFileSync(file, `
  import cluster, { SCHED_RR } from 'node:cluster';
  import { Resolver } from 'node:dns/promises';
  import { statfsSync } from 'node:fs';
  import { statfs } from 'node:fs/promises';
  import { ReadableStream, WritableStream, TransformStream } from 'node:stream/web';
  import { text } from 'node:stream/consumers';
  import test, { describe, it } from 'node:test';
  import testModule = require('node:test');
  import type { Worker } from 'node:worker_threads';
  import { inspect } from 'node:util';
  const resolver = new Resolver({ timeout: 100 });
  resolver.setServers(['127.0.0.1']);
  const servers: string[] = resolver.getServers();
  const blocks: bigint = statfsSync('.', { bigint: true }).blocks;
  const files: number = (await statfs('.')).files;
  const fd: number | undefined = process.stdout.fd;
  process.on('worker', (worker) => worker.postMessage('start'));
  process.on('warning', (warning) => warning.detail?.toUpperCase());
  process.once('exit', (code) => {
    code.toFixed();
    // @ts-expect-error Exit codes are numeric.
    code.toUpperCase();
  });
  const policy: number = SCHED_RR;
  cluster.on('exit', (worker) => worker.process.pid);
  require('cluster').once('fork', (worker) => worker.id.toFixed());
  // @ts-expect-error Inherited methods are not named ESM exports.
  import { on } from 'node:cluster';
  testModule('example', (t) => t.mock.reset());
  require('node:test')('example', (t) => t.name.toUpperCase());
  describe('suite', (suite) => {
    suite.fullName.toUpperCase();
    it.skip('example', { timeout: 100 }, (t) => t.mock.reset());
    it.expectFailure('example', (t) => t.name.toUpperCase());
  });
  const done: Promise<void> = test('example', (t) => t.test('nested', (child) => child.name.toUpperCase()));
  // @ts-expect-error Options and callbacks must agree across aliases.
  it.only('example', { timeout: '1s' }, () => {});
  // @ts-expect-error A suite context cannot create a subtest.
  describe('suite', (suite) => suite.test('nested'));
  const stream = new ReadableStream<number>({
    start(controller) {
      controller.enqueue(1);
      // @ts-expect-error Only numeric chunks are accepted.
      controller.enqueue('one');
    },
  });
  const reader = stream.getReader();
  const result = await reader.read();
  if (!result.done) result.value.toFixed();
  const closed: Promise<void> = reader.closed;
  await reader.cancel();
  const output = new WritableStream<number>({ write(chunk) { chunk.toFixed(); } });
  const writer = output.getWriter();
  const pending: Promise<void> = writer.write(1);
  // @ts-expect-error Mismatched stream payload.
  writer.write('a');
  const transform = new TransformStream<number, string>({
    transform(chunk, controller) { controller.enqueue(chunk.toFixed()); },
  });
  const content: string = await text(transform.readable);
  const item = await ReadableStream.from(['test']).getReader().read();
  if (!item.done) item.value.toUpperCase();
  declare const worker: Worker;
  const utilization: number = worker.performance.eventLoopUtilization().utilization;
  const cpu: number = (await worker.cpuUsage()).user;
  await using profile = await worker.startCpuProfile();
  inspect(worker, false, null, true);
  const buf = Buffer.from('abc');
  const found: boolean = buf.includes('c', 0, 2, 'utf8');
  const index: number = buf.indexOf('c', 0, 3);
  buf.lastIndexOf('c', 0, 'utf8');
  buf.fill('6162', 'hex').write('abc', 0, 'utf8');
  const slice: string = buf.utf8Slice(0, 2);
  const length: number = buf.hexWrite('aa');
  const byte: number = buf.readUint8();
  const bytes: Buffer = Buffer.allocUnsafe(16, 8);
  // @ts-expect-error The end offset must be numeric.
  buf.includes('a', 0, true);
  // @ts-expect-error Unknown encoding.
  buf.fill('a', 'bad-encoding');
  process.title = 'example';
  process.env.EXAMPLE = 'value';
  ${readOnly.map((name) => `// @ts-expect-error Read-only property.\nprocess.${name} = process.${name};`).join('\n')}
`);
const options = {
  target: ts.ScriptTarget.ESNext,
  module: ts.ModuleKind.NodeNext,
  lib: ['lib.esnext.d.ts'],
  types: [],
  strict: true,
  noEmit: true,
};
const cjs = tmpdir.resolve('example.cts');
fs.writeFileSync(cjs, `
  import Module = require('node:module');
  import Stream = require('stream');
  const instance: Module = new Module('app');
  const stream: Stream = new Stream();
  stream.on('data', () => {});
  Module.isBuiltin(instance.id);
`);
const program = ts.createProgram([declarations, file, cjs], options);
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));

// A manually refined signature must still accept all documented parameters.
const checker = program.getTypeChecker();
const source = program.getSourceFile(file);
const buffer = checker.resolveName('Buffer', source, ts.SymbolFlags.Type | ts.SymbolFlags.Value, false);
const instances = checker.getDeclaredTypeOfSymbol(buffer);
const statics = checker.getTypeOfSymbolAtLocation(buffer, source);
const encodings = checker.resolveName('BufferEncoding', source, ts.SymbolFlags.Type, false);
for (const type of checker.getDeclaredTypeOfSymbol(encodings).types) {
  assert(Buffer.isEncoding(type.value), type.value);
}
for (const entry of methods) {
  const target = entry.static ? statics : instances;
  const method = target.getProperty(entry.name);
  assert(method, entry.signature);
  const signatures = checker.getTypeOfSymbolAtLocation(method, source).getCallSignatures();
  assert(signatures.some((signature) => signature.parameters.length >= entry.parameters.length), entry.signature);
}

// Simulate an embedder that omits the web bootstrappers.
const embedder = require('internal/options').getEmbedderOptions();
const { noBrowserGlobals } = embedder;
try {
  embedder.noBrowserGlobals = true;
  const types = require('internal/modules/builtin_types').generateTypes();
  fs.writeFileSync(declarations, types);
} finally {
  embedder.noBrowserGlobals = noBrowserGlobals;
}
fs.writeFileSync(file, `
  import { URL as NodeURL } from 'node:url';
  import { ReadableStream as NodeStream } from 'node:stream/web';
  new NodeURL('https://example.org');
  new NodeStream();
  clearImmediate(setImmediate(() => {}));
  // @ts-expect-error No global URL constructor.
  new URL('https://example.org');
  // @ts-expect-error No global fetch.
  fetch('https://example.org');
  // @ts-expect-error Web timers are omitted.
  setTimeout(() => {}, 0);
  // @ts-expect-error Streams are only available via the module.
  new ReadableStream();
`);
const embedded = ts.createProgram([declarations, file], options);
const errors = ts.getPreEmitDiagnostics(embedded);
assert.strictEqual(errors.length, 0, ts.formatDiagnostics(errors, ts.createCompilerHost(options)));
