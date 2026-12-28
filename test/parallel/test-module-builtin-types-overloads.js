'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const { constants } = require('node:os');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check the declarations with TypeScript.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
const declarations = tmpdir.resolve('node.d.ts');
const file = tmpdir.resolve('app.mts');
fs.writeFileSync(declarations, getBuiltinTypes());
fs.writeFileSync(file, `
  import { lookup } from 'node:dns';
  import { EventEmitter } from 'node:events';
  import http from 'node:http';
  import os from 'node:os';
  import { createInterface } from 'node:readline';
  import { Duplex, Readable } from 'node:stream';
  import { test } from 'node:test';
  import { constants } from 'node:zlib';

  await new Promise(resolve => setTimeout(resolve, 100));
  await new Promise(resolve => setImmediate(resolve));
  await new Promise(resolve => process.nextTick(resolve));
  setTimeout(value => value.toFixed(), 100, 42);
  // @ts-expect-error The argument must match the callback.
  setTimeout((value: number) => {}, 100, 'text');
  declare const timer: NodeJS.Timeout | undefined;
  clearTimeout(timer);
  clearInterval(timer);
  clearImmediate(undefined);

  class Sink extends Duplex {
    override _write(chunk: Buffer, encoding: BufferEncoding, done: (error?: Error | null) => void) {
      done();
    }
  }
  new Sink().end('done');
  async function* generate() { yield 'hello'; }
  Readable.from(generate());

  lookup('localhost', { all: true }, (err, addresses) => {
    const ips: string[] = addresses.map(item => item.address);
    // @ts-expect-error With all: true the result is an array.
    addresses.toUpperCase();
  });
  lookup('localhost', { family: 4 }, (err, address) => address.toUpperCase());
  const rl = createInterface({ input: process.stdin });
  rl.write(null, { ctrl: true, name: 'u' });
  createInterface(process.stdin, process.stdout).write('hello');
  // @ts-expect-error The options object requires an input stream.
  createInterface({ output: process.stdout });
  // @ts-expect-error Passing null requires a key.
  rl.write(null);
  http.createServer(req => {
    const token: string | undefined = req.headers.authorization;
  });
  http.globalAgent = new http.Agent();
  EventEmitter.defaultMaxListeners = 20;
  test('context', t => t.assert.ok(true));
  Error.captureStackTrace({}, Sink);
  Error.stackTraceLimit = 20;
  delete require.cache[require.resolve('./app.mjs')];

  const errno: number = os.constants.errno.ENOENT;
  const signals: Record<${Object.keys(constants.signals).map((name) => JSON.stringify(name)).join(' | ')}, number> =
    os.constants.signals;
  const quality: number = constants.BROTLI_PARAM_QUALITY;
  // @ts-expect-error Native constants are read-only.
  constants.BROTLI_PARAM_QUALITY = 1;
`);
if (common.hasCrypto) {
  fs.appendFileSync(file, `
    import { constants as cryptoConstants, createSign, hash, randomInt } from 'node:crypto';
    import { constants as http2Constants } from 'node:http2';
    import { Agent } from 'node:https';
    import tls from 'node:tls';
    const padding: number = cryptoConstants.RSA_PKCS1_PADDING;
    const method: string = http2Constants.HTTP2_METHOD_GET;
    new Agent({ rejectUnauthorized: false });
    tls.DEFAULT_MIN_VERSION = 'TLSv1.3';
    const n: number = randomInt(10);
    const m: number = randomInt(1, 10);
    const result: void = randomInt(10, (err, value) => {
      // @ts-expect-error The failure callback receives only the error.
      value.toFixed();
      if (err) throw err;
      value.toFixed();
    });
    randomInt(1, 10, err => { if (err) throw err; });
    const promised: Promise<number> = require('node:util').promisify(randomInt)(10);
    const digest: string = hash('sha256', 'input').toUpperCase();
    const bytes: Buffer = hash('sha256', 'input', { outputEncoding: 'buffer' });
    // @ts-expect-error Requesting a buffer does not return a string.
    hash('sha256', 'input', 'buffer').toUpperCase();
    createSign('sha256').sign({ key: 'pem', passphrase: 'password' });
    // @ts-expect-error The options object requires a key.
    createSign('sha256').sign({ passphrase: 'password' });
  `);
}
if (common.hasSQLite) {
  fs.appendFileSync(file, `
    import { constants as sqliteConstants, Database } from 'node:sqlite';
    const ok: number = sqliteConstants.SQLITE_OK;
    const db = new Database(':memory:');
    db.limits.sqlLength = 100000;
    const sql = db.createTagStore();
    sql.run\`INSERT INTO users VALUES (\${42})\`;
    sql.get\`SELECT 1\`;
    sql.all\`SELECT 1\`;
    sql.iterate\`SELECT 1\`;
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
const program = ts.createProgram([declarations, file], options);
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));
