// Flags: --expose-internals --experimental-vm-modules --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const { getBuiltinAPI } = require('internal/modules/builtin_types');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check the runtime with TypeScript.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
const file = tmpdir.resolve('node.d.ts');
fs.writeFileSync(file, getBuiltinTypes());
const program = ts.createProgram([file], {
  target: ts.ScriptTarget.ESNext,
  module: ts.ModuleKind.NodeNext,
  lib: ['lib.esnext.d.ts'],
  types: [],
});
const checker = program.getTypeChecker();
const modules = new Map(checker.getAmbientModules().map((symbol) => [symbol.name.slice(1, -1), symbol]));

// Collect all prototypes first. A parent may be exported by a different
// module, and two modules may re-export the same constructor.
const classes = new Map();
for (const [id, { entries }] of Object.entries(getBuiltinAPI().modules)) {
  if (id === 'node:sys' || id === 'node:assert/strict') continue;
  if (!entries.some((e) => e.kind === 'class' && !e.typeOnly)) continue;
  const builtin = require(id);
  const symbols = new Map(checker.getExportsOfModule(modules.get(id)).map((symbol) => [symbol.name, symbol]));
  for (const { name, kind, typeOnly, moduleExports } of entries) {
    if (kind !== 'class' || typeOnly) continue;
    const constructor = builtin[name];
    if (moduleExports) assert.strictEqual(constructor, builtin, id);
    const prototype = constructor?.prototype;
    assert(prototype, `${id}.${name}`);
    if (classes.has(prototype)) continue;
    const symbol = symbols.get(name);
    assert(symbol, `${id}.${name}`);
    classes.set(prototype, {
      key: `${id}.${name}`,
      constructor,
      staticType: checker.getTypeOfSymbol(symbol),
      type: checker.getDeclaredTypeOfSymbol(symbol),
    });
  }
}

// These implementation methods are visible on the prototype but are not
// part of the documented API. Keep exceptions specific to their owner.
const undocumented = new Map([
  ['node:child_process.ChildProcess', ['spawn']],
  ['node:dgram.Socket', ['sendto']],
  ['node:events.EventEmitter', ['init']],
  ['node:http.Agent', ['addRequest', 'createSocket', 'removeSocket']],
  ['node:http.ClientRequest', ['onSocket', 'clearTimeout']],
  ['node:http.ServerResponse', ['assignSocket', 'detachSocket']],
  ['node:http2.Http2ServerResponse', ['setTrailer']],
  ['node:https.Agent', ['addRequest']],
  ['node:module.Module', ['load', 'runMain']],
  ['node:readline.Interface', ['setupHistoryManager', 'clearLine']],
  ['node:readline/promises.Interface', ['setupHistoryManager', 'clearLine']],
  ['node:repl.REPLServer', ['createContext', 'resetContext', 'complete']],
  ['node:stream.Readable', ['ReadableState']],
  ['node:stream.Stream', ['destroy']],
  ['node:stream.Writable', ['WritableState', 'writeKnownBuffer']],
  ['node:string_decoder.StringDecoder', ['text']],
  ['node:tls.TLSSocket', ['setServername', 'setSession']],
  ['node:url.Url', ['parseHost']],
  ['node:vfs.VirtualFileSystem', ['shouldHandleNormalized']],
]);

const missing = [];
function checkMethods(target, type, key) {
  for (const member of Object.getOwnPropertyNames(target)) {
    if (member.startsWith('_') || member in Object.prototype) continue;
    const descriptor = Object.getOwnPropertyDescriptor(target, member);
    if (typeof descriptor.value !== 'function' || undocumented.get(key)?.includes(member)) continue;
    const symbol = type.getProperty(member);
    const property = symbol && checker.getTypeOfSymbol(symbol);
    if (!property || !(property.getCallSignatures().length || property.getConstructSignatures().length)) {
      missing.push(`${key}.${member}()`);
    }
  }
}

for (const [prototype, { key, constructor, staticType, type }] of classes) {
  checkMethods(constructor, staticType, key);
  checkMethods(prototype, type, key);
  // Include methods contributed by internal base classes such as ResolverBase.
  // The TypeScript standard library supplies the typed array methods.
  let base = Object.getPrototypeOf(prototype);
  while (base && base !== Object.prototype && base !== Uint8Array.prototype && !classes.has(base)) {
    checkMethods(base, type, key);
    base = Object.getPrototypeOf(base);
  }
  const parent = classes.get(base);
  if (parent && !checker.isTypeAssignableTo(type, parent.type)) {
    missing.push(`${key} does not implement ${parent.key}`);
  }
}
assert.deepStrictEqual(missing, []);
