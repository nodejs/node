'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { spawnSyncAndAssert } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check TypeScript compatibility.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
spawnSyncAndAssert(process.execPath, ['--init-types'], { cwd: tmpdir.path }, {});

// A package can re-export a bare built-in and add its own methods.
fs.writeFileSync(tmpdir.resolve('files.mts'), "export * from 'fs';\n");
fs.writeFileSync(tmpdir.resolve('files.d.cts'), `
  import fs = require('fs');
  export = fs;
`);
fs.writeFileSync(tmpdir.resolve('require.cts'), `
  import type * as fs from './files.cjs';
  const files: typeof fs = require('fs');
  const contents: string = files.readFileSync('file', 'utf8');
  const stats: fs.Stats = files.statSync('file');
`);
fs.writeFileSync(tmpdir.resolve('main.mts'), `
  import * as files from './files.mjs';
  import { spawn, execFile, fork } from 'node:child_process';
  import dgram from 'node:dgram';
  import { tracingChannel } from 'node:diagnostics_channel';
  import { EventEmitter, on } from 'node:events';
  import fs from 'fs';
  import http from 'node:http';
  import Module, { createRequire } from 'node:module';
  import { Socket } from 'node:net';
  import { PerformanceMark } from 'node:perf_hooks';
  import readline from 'node:readline';
  import { Interface as AsyncInterface } from 'node:readline/promises';
  import Stream from 'node:stream';
  import type { PipelineSource, PipelineDestination } from 'node:stream';
  import { pipeline } from 'node:stream/promises';
  import { parse } from 'node:url';
  import { debounce, inherits, parseArgs } from 'node:util';
  import { Gzip } from 'node:zlib';

  const paths: string[] | null = createRequire(import.meta.url).resolve.paths('example');
  const id: string = new Module('app').id;
  new Stream().on('data', () => {});
  new (require('node:module'))('app');
  new (require('node:stream'))();
  new dgram.Socket('udp4');
  new readline.Interface(process.stdin, process.stdout);
  new AsyncInterface({ input: process.stdin });
  new PerformanceMark('start', { startTime: 0 });
  new Gzip({ level: 9 });
  // @ts-expect-error A performance mark needs a name.
  new PerformanceMark();
  process.report.excludeNetwork = true;
  // @ts-expect-error The permission model is disabled by default.
  process.permission.has('fs.read');
  // @ts-expect-error The IPC channel is optional.
  process.channel.ref();
  // @ts-expect-error Only an IPC child has send().
  process.send('ready');
  process.send?.('ready');
  // @ts-expect-error Only an IPC child has disconnect().
  process.disconnect();
  ${common.hasInspector ? `
    require('node:inspector').console.log('message');
    require('node:inspector/promises').console.time('label');
  ` : ''}
  const contents: Buffer = files.readFileSync('file');
  const stats: files.Stats = fs.statSync('file');
  const mode: fs.Mode = 0o700;
  const opts: fs.MakeDirectoryOptions = { mode, recursive: true };
  const encoding: NodeJS.BufferEncoding = 'utf8';
  const arch: NodeJS.Architecture = process.arch;
  const usage: NodeJS.CpuUsage = process.cpuUsage();
  const ram: NodeJS.MemoryUsage = process.memoryUsage();
  const tcp: import('node:net').SocketConnectOpts = { port: new URL('http://localhost:8080').port };
  new Socket().connect(tcp);
  const target = new EventTarget();
  target.addEventListener('change', { handleEvent(event) { event.preventDefault(); } });
  const wasm = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]);
  const valid: boolean = WebAssembly.validate(wasm);
  const instance: WebAssembly.Instance = await WebAssembly.instantiate(await WebAssembly.compile(wasm));
  const bytesInMemory: ArrayBufferLike = new WebAssembly.Memory({ initial: 1 }).buffer;
  const gc: number = require('node:perf_hooks').constants.NODE_PERFORMANCE_GC_MAJOR;
  const repl = require('node:repl');
  repl.writer(new repl.Recoverable(new SyntaxError())).trim();
  const dns = require('node:dns');
  dns.resolve4('localhost', { ttl: true }, (err, records) => records[0].ttl.toFixed());
  dns.resolveMx('localhost', (err, records) => records[0].exchange.trim());
  dns.resolveSoa('localhost', (err, record) => record.nsname.trim());
  dns.resolveAny('localhost', (err, records) => {
    for (const record of records) {
      if (record.type === 'SRV') record.port.toFixed();
    }
  });
  ${common.hasFFI ? `
    import { dlopen, types } from 'node:ffi';
    const type: 'int32' = types.INT_32;
    using handle = dlopen('library');
    handle.functions.add(20, 22);
  ` : ''}
  const link: string = await fs.promises.readlink('file');
  const bytes: Buffer = fs.readlinkSync('file', { encoding: 'buffer' });
  fs.realpath('file', (err, name) => name.trim());
  fs.realpath.native('file', 'buffer', (err, name) => name.readUInt8());
  fs.writeFile('file', 'data', err => {
    // @ts-expect-error Successful writes pass null.
    err.message;
    if (err !== null) err.code?.toUpperCase();
  });
  fs.truncate('file', err => {
    // @ts-expect-error Successful truncation passes null.
    err.code;
    if (err !== null) err.code?.toUpperCase();
  });
  fs.lchmod('file', 0o644, err => {
    // @ts-expect-error A successful permission change passes null.
    err.message;
    if (err !== null) err.code?.toUpperCase();
  });
  for await (const name of fs.promises.glob('*')) name.trim();
  for (const entry of fs.globSync('*', { withFileTypes: true })) entry.name.trim();
  // @ts-expect-error A glob without withFileTypes yields strings.
  fs.globSync('*')[0].isDirectory();

  const server: http.Server = http.createServer((req, res) => {
    req.trailers['x-checksum'];
    req.headersDistinct['x-name']?.map(value => value.trim());
    req.pipe(res).writeHead(200);
  }).listen(0).ref();
  server.close().closeAllConnections();
  class Request extends http.IncomingMessage { requestId = 1; }
  class Response extends http.ServerResponse<Request> { custom = true; }
  const classes = { IncomingMessage: Request, ServerResponse: Response };
  http.createServer(classes, (req, res) => {
    req.requestId.toFixed();
    res.req.requestId.toFixed();
    res.custom.valueOf();
    // @ts-expect-error The custom response only accepts a boolean.
    res.custom = 1;
  });
  new http.ClientRequest('http://localhost', res => res.resume());
  new http.Server((req, res) => res.end(req.url));
  class CustomRequest extends http.IncomingMessage {
    id = 1;
    constructor(socket: Socket) { super(socket); }
  }
  class CustomResponse extends http.ServerResponse<CustomRequest> {
    constructor(req: CustomRequest) { super(req, { highWaterMark: 1024 }); }
  }
  new http.Server({ IncomingMessage: CustomRequest, ServerResponse: CustomResponse }, (req, res) => {
    res.end(String(req.id + res.req.id));
  });
  // @ts-expect-error CustomResponse requires a CustomRequest.
  http.createServer({ IncomingMessage: Request, ServerResponse: CustomResponse });
  class PlainResponse extends http.ServerResponse { label = 'ok'; }
  const plain = { IncomingMessage: Request, ServerResponse: PlainResponse };
  http.createServer(plain, (req, res) => {
    res.end(res.label + req.requestId + res.req.requestId);
    // @ts-expect-error The request ID is a number.
    res.req.requestId.trim();
  });
  http.Server(plain).on('request', (req, res) => {
    res.label.trim();
    res.req.requestId.toFixed();
  });
  // @ts-expect-error A response requires the corresponding request.
  new http.ServerResponse();
  class SocketSubclass extends Socket {
    override _write(chunk: Buffer, encoding: BufferEncoding, done: (error?: Error | null) => void) {
      done();
    }
  }
  const socket: SocketSubclass = new SocketSubclass().setEncoding('utf8').setNoDelay();
  socket.write('message', null);
  process.stdout.end().on('finish', () => {});
  class CustomEmitter extends EventEmitter {
    override emit(event: string, ...args: any[]) { return super.emit(event, ...args); }
  }
  const emitter = new EventEmitter<{ data: [number] }>();
  emitter.emit('data', 1);
  // @ts-expect-error The event map requires a number.
  emitter.emit('data', 'text');
  // @ts-expect-error Unknown event.
  emitter.emit('other', 1);
  inherits(class Example {}, EventEmitter);
  on(new EventTarget(), 'change');
  const { port1 } = new MessageChannel();
  port1.onmessage = event => port1.postMessage(event.data);

  const args = ['--version'] as const;
  spawn('node', args);
  execFile('node', args);
  fork('file', args);
  const numbers = (async function* () { yield 42; }) satisfies PipelineSource<number>;
  const consume: PipelineDestination<typeof numbers, Promise<number>> = async (source, { signal }) => {
    let sum = 0;
    for await (const value of source) {
      signal.throwIfAborted();
      // @ts-expect-error Source items are numbers.
      value.trim();
      sum += value;
    }
    return sum;
  };
  const total: number = await pipeline(numbers, consume);
  await pipeline(numbers, async function* (source, { signal }) {
    signal.throwIfAborted();
    for await (const value of source) yield value.toFixed();
  }, async source => {
    for await (const text of source) {
      text.trim();
      // @ts-expect-error The transform yields strings.
      text.toFixed();
    }
  });
  // @ts-expect-error The destination resolves to a number.
  const text: string = await pipeline(numbers, consume);
  // @ts-expect-error A source of strings cannot supply numbers.
  const invalid: PipelineSource<number> = ['text'];
  const pair = new TransformStream<string, number>();
  await pipeline(pair, async source => {
    for await (const value of source) {
      value.toFixed();
      // @ts-expect-error Destinations read the output side of a TransformStream.
      value.trim();
    }
  });
  await pipeline(fs.createReadStream('file'), async function* (source, { signal }) {
    signal.throwIfAborted();
    source.setEncoding('utf8');
    yield* source;
  }, fs.createWriteStream('output'));
  parse('http://localhost', true).query.name;
  const query: string | null = parse('http://localhost').query;
  const raw: string | null = parse('http://localhost', undefined).query;
  declare const maybeParse: true | undefined;
  // @ts-expect-error An optional flag can leave the query unparsed.
  parse('http://localhost', maybeParse).query.name;
  const channel = tracingChannel<{ id: number }>('request');
  channel.subscribe({ start(message) { message.id.toFixed(); } });
  // @ts-expect-error The tracing context requires a numeric id.
  channel.traceSync(() => {}, { id: '1' });
  const { values } = parseArgs({ options: {
    port: { type: 'string', default: '80' },
    host: { type: 'string', default: undefined },
  } });
  values.port.trim();
  // @ts-expect-error An undefined default does not guarantee a value.
  values.host.trim();
  const omitted: undefined = parseArgs().tokens;
  for (const token of parseArgs({ tokens: true }).tokens) {
    if (token.kind === 'option') token.name.trim();
    if (token.kind === 'positional') token.value.trim();
    // @ts-expect-error Only options have names.
    token.name;
  }
  const delayed = debounce(async (id: number) => id.toFixed(), 10).unref().ref();
  const pending: Promise<string> | null = delayed.pending;
  const result: string = await delayed(1);
  // @ts-expect-error The wrapped function requires a number.
  delayed('text');
  delayed.flush();
  delayed.cancel();
  ${common.hasCrypto ? `
    import https from 'node:https';
    import http2 from 'node:http2';
    import tls from 'node:tls';
    const peer = new tls.TLSSocket(new Socket()).getPeerCertificate(true);
    // @ts-expect-error A connected peer may have sent no certificate.
    if (peer) peer.subject.CN;
    if (peer?.subject) peer.issuerCertificate.subject.CN;
    SubtleCrypto.supports('generateKey', { name: 'AES-GCM', length: 256 });
    crypto.subtle.digest({ name: 'TurboSHAKE256', outputLength: 512 }, new Uint8Array());
    https.request({ checkServerIdentity(host, cert) { return tls.checkServerIdentity(host, cert); } });
    https.request({ checkServerIdentity: () => null });
    https.createServer().listen(0).closeAllConnections();
    https.createServer(classes, (req, res) => {
      req.requestId.toFixed();
      res.custom.valueOf();
    });
    https.createServer(plain, (req, res) => res.end(res.label + res.req.requestId));
    new https.Server(plain, (req, res) => res.end(res.label + req.requestId));
    new tls.Server({}, socket => socket.getProtocol());
    tls.createServer().listen(0).addContext('localhost', {});
    http2.createSecureServer({}).listen(0).setTimeout(100);
    const h2 = http2.createServer((req, res) => {
      const path: string | undefined = req.headers[':path'];
      // @ts-expect-error Http2ServerResponse.setTimeout returns undefined.
      res.setTimeout(100).end();
    }).listen(0);
    h2.on('stream', stream => stream.session?.altsvc('clear', 1));
    h2.on('stream', (stream, headers) => {
      new http2.Http2ServerRequest(stream, headers, undefined, []);
      new http2.Http2ServerResponse(stream).end();
    });
    declare const session: http2.ServerHttp2Session;
    session.on('stream', stream => stream.respond({ ':status': 200 }));
    // @ts-expect-error HTTP/2 close does not return the server.
    h2.close().ref();
  ` : ''}
`);

const config = ts.readConfigFile(tmpdir.resolve('tsconfig.json'), ts.sys.readFile);
const parsed = ts.parseJsonConfigFileContent(config.config, ts.sys, tmpdir.path);
assert.deepStrictEqual(parsed.errors, []);
assert.strictEqual(parsed.options.skipLibCheck, true);
const options = { ...parsed.options, strict: true, skipLibCheck: false };
const program = ts.createProgram(parsed.fileNames, options);
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));

for (const lib of ['lib.es2020.d.ts', 'lib.es2022.d.ts']) {
  const strictOptions = { ...options, exactOptionalPropertyTypes: true, lib: [lib] };
  const strictProgram = ts.createProgram(parsed.fileNames, strictOptions);
  const errors = ts.getPreEmitDiagnostics(strictProgram);
  assert.strictEqual(errors.length, 0, ts.formatDiagnostics(errors, ts.createCompilerHost(strictOptions)));
}
