'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert } = require('../common/child_process');

if (!fs.existsSync(require('node:path').resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('TypeScript is unavailable. Install the documentation dependencies to run this test.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
spawnSyncAndAssert(process.execPath, ['--init-types'], { cwd: tmpdir.path }, {});

const file = tmpdir.resolve('main.mts');
fs.writeFileSync(tmpdir.resolve('extension.d.ts'), `
  /// <reference types="node" />
  declare namespace NodeJS {
    interface Process { readonly application: string }
    interface ProcessVersions { readonly application: string }
  }
`);
fs.writeFileSync(file, `
  import { readFileSync, statSync } from 'node:fs';
  import { readFile, unlink } from 'fs/promises';
  import { join } from 'node:path';
  import { getBuiltinTypes } from 'node:module';
  const file = join(process.cwd(), 'example');
  const text: string = readFileSync(file, 'utf8');
  const bytes: Buffer = await readFile(file);
  const declarations: string = getBuiltinTypes();
  // @ts-expect-error Metadata is private to the generator.
  import { getBuiltinAPI } from 'node:module';
  const ext: string = require('path').extname(file);
  const timer: NodeJS.Timeout = setTimeout(() => {}, 100);
  const answer: number = Buffer.from(text).readUInt8();
  const size: bigint = statSync(file, { bigint: true }).size;
  const removed: Promise<void> = unlink(file);
  const url: string = import.meta.url;
  const info: string = process.application + process.versions.application;

  import { exec, execFile, type ExecOptions } from 'node:child_process';
  import { fstat, readdir, stat, watch, type Stats, type BigIntStats } from 'node:fs';
  import { createServer } from 'node:http';
  import { connect } from 'node:net';
  import { createInterface } from 'node:readline';
  import { Transform } from 'node:stream';
  import { promisify } from 'node:util';
  import { DefaultDeserializer, DefaultSerializer } from 'node:v8';
  await promisify(setTimeout)(100);
  const stats: Stats = await promisify(stat)(file);
  const kb: number = stats.size / 1024;
  const big: BigIntStats = await promisify(fstat)(0, { bigint: true });
  const names: string[] = await promisify(readdir)('.');
  stat(file, { bigint: true }, (err, result) => {
    const ns: bigint = result.mtimeNs;
    // @ts-expect-error BigIntStats uses bigint for file sizes.
    const invalid: number = result.size;
  });
  watch(file, (event, name) => name?.trim());
  watch(file, { encoding: 'buffer' }, (event, name) => name?.readUInt8());
  exec('ls', (err, out) => out.trim());
  const result: Buffer = (await promisify(execFile)('ls', { encoding: 'buffer' })).stdout;
  declare const options: ExecOptions;
  const output: string | Buffer = (await promisify(exec)('ls', options)).stdout;
  createServer({ keepAliveTimeout: 1000 }, async (req, res) => {
    for await (const chunk of req) res.write(chunk);
    res.end();
  });
  for await (const line of createInterface({ input: process.stdin })) line.trim();
  new Transform({ transform(chunk, encoding, done) { this.push(chunk); done(); } });
  const serializer = new DefaultSerializer();
  serializer.writeHeader();
  new DefaultDeserializer(serializer.releaseBuffer()).readHeader();
  const count: number = new CountQueuingStrategy({ highWaterMark: 2 }).size();
  // @ts-expect-error A TCP connection needs a port.
  connect({ prt: 80 });
  ${common.hasCrypto ? `
    import { generateKeyPair, generateKeyPairSync, type KeyObject } from 'node:crypto';
    import { Agent, get } from 'node:https';
    get({ agent: new Agent({ keepAlive: true }) });
    const key: KeyObject = generateKeyPairSync('ed25519').privateKey;
    const pair = await promisify(generateKeyPair)('rsa', {
      modulusLength: 2048,
      publicKeyEncoding: { format: 'pem', type: 'spki' },
      privateKeyEncoding: { format: 'der', type: 'pkcs8' },
    });
    const pem: string = pair.publicKey;
    const der: Buffer = pair.privateKey;
    // @ts-expect-error RSA requires modulusLength.
    generateKeyPairSync('rsa');
  ` : ''}
`);
const config = ts.readConfigFile(tmpdir.resolve('tsconfig.json'), ts.sys.readFile);
const parsed = ts.parseJsonConfigFileContent(config.config, ts.sys, tmpdir.path);
assert.deepStrictEqual(parsed.errors, []);
const options = { ...parsed.options, strict: true, skipLibCheck: false, noEmit: true };
const program = ts.createProgram(parsed.fileNames, options);
const diagnostics = ts.getPreEmitDiagnostics(program);
assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));
assert(program.getSourceFiles().every((source) => !source.fileName.includes('node_modules/@types/node')));

fs.writeFileSync(file, `
  import { join } from 'node:path';
  import { readFileSync } from 'node:fs';
  join('a', 42);
  const invalid: number = readFileSync('file', 'utf8');
  process.missingBuiltinProperty;
`);
const invalid = ts.createProgram(parsed.fileNames, options);
const errors = invalid.getSemanticDiagnostics(invalid.getSourceFile(file));
assert.deepStrictEqual(errors.map((error) => error.code), [2345, 2322, 2339]);
