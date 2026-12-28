// Flags: --experimental-vm-modules --experimental-stream-iter --experimental-eventsource --experimental-webstorage --experimental-web-worker --experimental-fileapi
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const { constants } = require('node:os');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check the examples with TypeScript.');
}
if (!common.hasCrypto || !common.hasSQLite || !common.hasInspector) {
  common.skip('The example diagnostics require crypto, SQLite and the inspector.');
}
const ts = require('../../tools/doc/node_modules/typescript');
const docs = path.resolve(__dirname, '../../doc/api');
const options = {
  target: ts.ScriptTarget.ESNext,
  lib: ['lib.esnext.d.ts'],
  module: ts.ModuleKind.NodeNext,
  moduleDetection: ts.ModuleDetectionKind.Force,
  types: [],
  noEmit: true,
};
const host = ts.createCompilerHost(options);
const declarations = tmpdir.resolve('node.d.ts');
const files = new Map([[declarations, getBuiltinTypes()]]);
const locations = new Map();
const modules = [declarations];
const snippets = [declarations];
// These pages cover native embedding, command-line usage or modules that
// require a separate build configuration.
const excluded = new Set([
  'addons.md', 'cli.md', 'embedding.md', 'ffi.md', 'index.md', 'n-api.md', 'quic.md', 'synopsis.md',
]);

// Short JS excerpts often refer to an instance introduced in the surrounding
// text. Names such as "response" and "socket" have different types per page.
const receivers = {
  dgram: { socket: 'Socket' },
  events: { server: 'EventEmitter' },
  http: { server: 'Server', request: 'ClientRequest', response: 'ServerResponse', message: 'ServerResponse' },
  http2: {
    request: 'Http2ServerRequest', response: 'Http2ServerResponse',
    session: 'Http2Session', stream: 'ServerHttp2Stream',
  },
  inspector: { session: 'Session' },
  net: { server: 'Server', socket: 'Socket' },
  stream: { reader: 'Readable', writer: 'Writable' },
  tls: { server: 'Server', tlsSocket: 'TLSSocket' },
};

function withReceivers(module, section, code) {
  if (module === 'sqlite' && /\b(?:sqlTagStore|statement)\./.test(code) &&
      !/\b(?:const|let|var) (?:id|value)\b/.test(code)) {
    code = `const id = 1, value = 1;\n${code}`;
  }
  if (module === 'stream' && /\bstream\.(?:cork|write)\(/.test(code)) {
    code = `/** @type {import('node:stream').Writable} */ var stream;\n${code}`;
  }
  for (const [name, type] of Object.entries(receivers[module] ?? {})) {
    if (!new RegExp(`\\b${name}\\s*\\.`).test(code) ||
        new RegExp(`\\b(?:const|let|var) ${name}\\b`).test(code)) continue;
    const incoming = module === 'http' && name === 'request' && section.includes('## Class: `http.IncomingMessage`');
    code = `/** @type {import('node:${module}').${incoming ? 'IncomingMessage' : type}} */ var ${name};\n${code}`;
  }
  return code;
}

// Compile each code fence as a module. NodeRequire already resolves literal
// specifiers, including property accesses such as require('fs').promises.
for (const page of fs.readdirSync(docs).sort()) {
  if (!page.endsWith('.md')) continue;
  const source = fs.readFileSync(path.join(docs, page), 'utf8').replaceAll('\r\n', '\n');
  const counts = new Map();
  const headings = source.matchAll(/^#+ (.+)$/gm);
  let heading = headings.next().value;
  let title = '';
  for (const match of source.matchAll(/^(> )? *```([mc]?[jt]s)\b[^\n]*\n([\s\S]*?)^\1 *```/gm)) {
    const [, quote, language, body] = match;
    const code = quote ? body.replace(/^> ?/gm, '') : body;
    const snippet = language === 'js';
    if (!snippet && excluded.has(page)) continue;
    const extension = snippet ? 'mjs' : language.startsWith('c') ? 'cts' : 'mts';
    const module = page.slice(0, -3);
    // Identify an example by its section and language. Editing its text
    // keeps the same diagnostic expectations, even when comments change.
    while (heading && heading.index < match.index) {
      title = heading[1].replaceAll('`', '');
      heading = headings.next().value;
    }
    const key = `${module}#${title} ${language}`;
    const index = (counts.get(key) ?? 0) + 1;
    counts.set(key, index);
    const id = `${key}:${index}`;
    const file = tmpdir.resolve(`${module}-${files.size}.${extension}`);
    const section = source.slice(0, match.index);
    const contents = snippet ? withReceivers(module, section, code) : code;
    files.set(file, contents);
    (snippet ? snippets : modules).push(file);
    locations.set(file, { id, location: `${page}:${section.split('\n').length}` });
  }
}

const readFile = host.readFile;
host.readFile = (file) => files.get(path.normalize(file)) ?? readFile(file);
const examples = ts.createProgram(modules, options, host);
// Plain JS excerpts often assume earlier imports. Supply their actual Node
// types in a separate program so complete examples still need their imports.
const context = tmpdir.resolve('snippet-context.d.ts');
files.set(context, `
  declare const { async_hooks, cluster, dgram, dns, domain, fs, http, http2,
    https, inspector, net, path, punycode, querystring, readline, stream, tls, util, v8, vm, zlib }: NodeJS.BuiltinModules;
  declare const assert: typeof import('node:assert');
  declare const test: typeof import('node:test');
  declare const { it, describe, suite, before, beforeEach, after, afterEach, mock }: typeof test;
  declare const { AsyncResource, AsyncLocalStorage }: typeof import('node:async_hooks');
  declare const { Readable, Writable, Duplex, Transform, addAbortSignal, duplexPair, finished }: typeof stream;
  declare const { Database }: typeof import('node:sqlite');
  declare const { EventEmitter }: typeof import('node:events');
  declare const { Assert }: typeof import('node:assert');
  declare const { Console }: typeof import('node:console');
  declare const dnsPromises: typeof import('node:dns/promises');
  declare const asyncLocalStorage: import('node:async_hooks').AsyncLocalStorage;
  declare const emitter: import('node:events').EventEmitter;
  declare const x509: import('node:crypto').X509Certificate;
  declare const outgoingMessage: import('node:http').OutgoingMessage;
  declare const readable: import('node:stream').Readable;
  declare const transform: typeof Transform;
  declare function getReadableStreamSomehow(): import('node:stream').Readable;
  declare function getWritableStreamSomehow(): import('node:stream').Writable;
  declare const rl: import('node:readline').Interface;
  declare const db: import('node:sqlite').Database;
  declare const sqlTagStore: import('node:sqlite').SQLTagStore;
`);
const javascript = ts.createProgram([...snippets, context], {
  ...options, allowJs: true, checkJs: true,
}, host);
const contextErrors = javascript.getSemanticDiagnostics(javascript.getSourceFile(context));
assert.strictEqual(contextErrors.length, 0, ts.formatDiagnostics(contextErrors, host));
// Keep duplicate codes so an additional error cannot hide behind another
// diagnostic in the same example.
const expected = new Map(Object.entries(require('../fixtures/builtin-types-doc-examples.json')));
const failures = [];
for (const [file, { id, location }] of locations) {
  const program = file.endsWith('.mjs') ? javascript : examples;
  const source = program.getSourceFile(file);
  assert(source, file);
  // A syntax error in one example must not suppress other semantic checks.
  const diagnostics = [...program.getSyntacticDiagnostics(source), ...program.getSemanticDiagnostics(source)];
  const codes = diagnostics.map((d) => d.code);
  const known = expected.get(id) ?? [];
  // The dlopen examples explicitly assume the platform supplies this flag.
  if (!('RTLD_NOW' in constants.dlopen) && source.text.includes('constants.dlopen.RTLD_NOW')) {
    assert.strictEqual(codes.shift(), 2339);
  }
  expected.delete(id);
  if (codes.length !== known.length || codes.some((code, i) => code !== known[i])) {
    failures.push(`${location} (${id}) expected [${known}], got [${codes}]`,
                  ts.formatDiagnostics(diagnostics, host));
  }
}
assert.deepStrictEqual(failures, []);
// A fixed or removed example should disappear from the fixture too.
assert.deepStrictEqual([...expected.keys()], []);
