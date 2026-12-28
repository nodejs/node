'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert } = require('../common/child_process');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to run the language service test.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
spawnSyncAndAssert(process.execPath, ['--init-types'], { cwd: tmpdir.path }, {});

const js = tmpdir.resolve('example.mjs');
const source = `
  // @ts-check
  import { spawn } from 'node:child_process';
  import { readFileSync } from 'node:fs';
  const child = spawn('node', { /*options*/ });
  spawn('node', { cwd: '.' });
  child.on('exit', (code, signal) => console.log(code, signal));
  const text = readFileSync('input', 'utf8');
  text.toUpperCase();
`;
fs.writeFileSync(js, source);
fs.writeFileSync(tmpdir.resolve('lib.mts'), 'export const file: string = "input";');
fs.writeFileSync(tmpdir.resolve('main.mts'), `
  import { file } from './lib.mts';
  import { AsyncLocalStorage } from 'node:async_hooks';
  import { spawn, spawnSync } from 'node:child_process';
  import { mkdirSync, promises } from 'node:fs';
  import { createServer, get, type ClientRequestArgs, type RequestListener } from 'node:http';
  import type { Transferable, WorkerOptions } from 'node:worker_threads';
  import { isIP } from 'node:net/promises';
  import { PassThrough, isDisturbed, type DuplexOptions } from 'node:stream';
  import { pipeline } from 'node:stream/promises';
  import { setTimeout as wait } from 'node:timers/promises';
  import { fileURLToPath } from 'node:url';
  import { lookup } from 'node:dns/promises';
  import { gzipSync } from 'node:zlib';
  import { parseArgs } from 'node:util';
  import { once, EventEmitter } from 'node:events';
  const storage = new AsyncLocalStorage<number>();
  using scope = storage.withScope(1);
  // @ts-expect-error The scope uses the store type.
  storage.withScope('one');
  const text: string = await promises.readFile(file, 'utf8');
  const bytes: Buffer = await promises.readFile(file);
  const handle = await promises.open(file);
  const fileSize: bigint = (await handle.stat({ bigint: true })).size;
  const entries = await promises.readdir('.', { encoding: 'buffer', withFileTypes: true });
  const entryName: Buffer = entries[0].name;
  const created: string | undefined = await promises.mkdir('example', { recursive: true });
  // @ts-expect-error A missing path can return undefined.
  const missing: number = (await promises.stat(file, { throwIfNoEntry: false })).size;
  // @ts-expect-error Misspelled option.
  mkdirSync(file, { recursve: true });
  // @ts-expect-error Result fields are not input options.
  spawnSync('node', { pid: 1 });
  const child = spawn('node', { cwd: '.' });
  child.stdout.pipe(process.stdout);
  const output: string = spawnSync('node', ['-v'], { encoding: 'utf8' }).stdout;
  const size: number = process.memoryUsage.rss();
  createServer((req, res) => res.end(req.url)).listen(3000, () => {});
  const handler: RequestListener = (req, res) => res.end(req.socket.remoteAddress?.toUpperCase());
  createServer(handler);
  ${common.hasCrypto ? `
    import type { ConnectionOptions } from 'node:tls';
    import type { SecureServerOptions } from 'node:http2';
    const tls: ConnectionOptions = { host: 'localhost', port: 443, ca: 'cert' };
    const h2: SecureServerOptions = { allowHTTP1: true, cert: 'cert', streamResetRate: 33, maxSessionMemory: 10 };
    // @ts-expect-error The documented limit must be numeric.
    h2.streamResetRate = '33';
  ` : ''}
  const httpOptions: ClientRequestArgs = { host: 'localhost', headers: { accept: 'text/plain' } };
  get(httpOptions, (res) => res.pipe(process.stdout));
  // @ts-expect-error Unsupported option.
  get({ hostt: 'localhost' });
  const ip: number = isIP('127.0.0.1');
  const opts: DuplexOptions = { readableHighWaterMark: 10 };
  const pass = new PassThrough(opts);
  const disturbed: boolean = isDisturbed(pass);
  await pipeline(pass, pass, pass, pass, pass, { end: true });
  const timer = setTimeout((n: number) => n.toFixed(), 5, 10);
  timer[Symbol.dispose]();
  const value: number = await wait(5, 10, { ref: false });
  const events = new EventEmitter<{ ready: [number] }>();
  events.on('ready', (n) => n.toFixed());
  // @ts-expect-error An explicit event map also restricts listener names.
  events.on('close', () => {});
  // @ts-expect-error Typed events enforce their payload.
  events.emit('ready', 'string');
  interface CustomEmitter extends EventEmitter {
    on(event: 'ready', listener: (id: number) => void): this;
  }
  const transferList: Transferable[] = [new ArrayBuffer(8)];
  const workerOptions: WorkerOptions = { name: 'example', transferList };
  const ws = new WebSocket('ws://localhost');
  ws.onclose = (event) => console.log(event.code.toFixed());
  ${common.hasSQLite ? "const item: string | null = sessionStorage.getItem('item');" : 'const item = null;'}
  const worker = new Worker('./worker.js', { name: 'example' });
  worker.postMessage(item);
  worker.terminate();
  const errorCode: number = new DOMException('error').code;
  const params = new URLSearchParams('foo=bar');
  for (const [key, value] of params) console.log(key.toLowerCase(), value);
  params.forEach((value, key) => console.log(key.toUpperCase(), value.toLowerCase()));
  fileURLToPath(new URL('file:///example'));
  const count: number = params.size;
  const quota: number | null = new QuotaExceededError('quota', { quota: 100 }).quota;
  const address: string = (await lookup('localhost')).address;
  const addresses: string[] = (await lookup('localhost', { all: true })).map((r) => r.address);
  const gzip: Buffer = gzipSync(text);
  const compressed: Buffer = gzipSync(text, { info: true }).buffer;
  const { values } = parseArgs({ options: { verbose: { type: 'boolean' } } });
  const verbose: boolean | undefined = values.verbose;
  const args: unknown[] = await once(new EventEmitter(), 'ready');
  const response: Response = await fetch(new URL('https://example.org'), { signal: AbortSignal.timeout(500) });
  // @ts-expect-error Node.js type stripping cannot execute enums.
  enum Example { Value }
  // @ts-expect-error Implementation modules are private.
  import { validateString } from 'node:internal/validators';
`);

const config = ts.readConfigFile(tmpdir.resolve('tsconfig.json'), ts.sys.readFile);
const project = ts.parseJsonConfigFileContent(config.config, ts.sys, tmpdir.path);
assert.deepStrictEqual(project.errors, []);
const options = { ...project.options, strict: true, skipLibCheck: false };
const host = {
  ...ts.sys,
  getCompilationSettings: () => options,
  getScriptFileNames: () => project.fileNames,
  getScriptVersion: () => '0',
  getScriptSnapshot(file) {
    const content = ts.sys.readFile(file);
    if (content !== undefined) return ts.ScriptSnapshot.fromString(content);
  },
  getCurrentDirectory: () => tmpdir.path,
  getDefaultLibFileName: ts.getDefaultLibFilePath,
};
const service = ts.createLanguageService(host);
const program = service.getProgram();
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));
const completions = service.getCompletionsAtPosition(js, source.indexOf('/*options*/'), {});
const names = new Set(completions.entries.map((entry) => entry.name));
assert(names.has('cwd'));
assert(names.has('stdio'));
assert(!names.has('pid'));
const cwd = service.getQuickInfoAtPosition(js, source.indexOf('cwd'));
assert.match(ts.displayPartsToString(cwd.documentation), /working directory/);
const info = service.getQuickInfoAtPosition(js, source.lastIndexOf('readFileSync'));
assert.match(ts.displayPartsToString(info.documentation), /contents/);
assert(info.tags.some((tag) => tag.name === 'since'));
const code = service.getQuickInfoAtPosition(js, source.indexOf('code, signal'));
assert.match(ts.displayPartsToString(code.displayParts), /number \| null/);
service.dispose();

// Window and worker projects supply different global constructors.
for (const lib of ['lib.dom.d.ts', 'lib.webworker.d.ts']) {
  const browser = ts.createProgram(project.fileNames, { ...options, lib: [...options.lib, lib] });
  const errors = ts.getPreEmitDiagnostics(browser);
  assert.strictEqual(errors.length, 0, ts.formatDiagnostics(errors, ts.createCompilerHost(options)));
}
