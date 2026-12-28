'use strict';

const {
  ArrayIsArray,
  ArrayPrototypeEvery,
  ArrayPrototypeFilter,
  ArrayPrototypeFind,
  ArrayPrototypeIncludes,
  ArrayPrototypeJoin,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypePushApply,
  ArrayPrototypeSlice,
  ArrayPrototypeSome,
  ArrayPrototypeSort,
  JSONParse,
  ObjectGetOwnPropertyDescriptor,
  ObjectKeys,
  ObjectSetPrototypeOf,
  RegExpPrototypeExec,
  SafeMap,
  SafeSet,
  StringPrototypeEndsWith,
  StringPrototypeIncludes,
  StringPrototypeIndexOf,
  StringPrototypeLastIndexOf,
  StringPrototypeReplaceAll,
  StringPrototypeSlice,
  StringPrototypeSplit,
  StringPrototypeStartsWith,
  StringPrototypeTrim,
} = primordials;

const { BuiltinModule } = require('internal/bootstrap/realm');
const { getEmbedderOptions, getOptionValue } = require('internal/options');
const { getBuiltinApi } = internalBinding('builtins');
const { hasInspector, hasOpenSSL } = internalBinding('config');
const { crc32: crc32String } = internalBinding('zlib');

const aliases = {
  '__proto__': null,
  'assert/strict': 'assert',
  'path/posix': 'path',
  'path/win32': 'path',
  'sys': 'util',
};

function isReadOnly(target, name) {
  const descriptor = ObjectGetOwnPropertyDescriptor(target, name);
  return descriptor !== undefined && !descriptor.writable && !descriptor.set;
}

// These tables depend on the platform and the libraries linked into Node.
// Inspect data descriptors only, since applications can extend the objects.
function constantProperties(table, nested = false) {
  const properties = [];
  for (const name of ObjectKeys(table)) {
    if (name === 'defaultCipherList' || !RegExpPrototypeExec(/^[a-zA-Z_]\w*$/, name)) { continue; }
    const value = ObjectGetOwnPropertyDescriptor(table, name)?.value;
    const type = typeof value;
    if (nested && type === 'object' && value !== null) {
      ArrayPrototypePush(properties, {
        __proto__: null, name, type: 'Object', readonly: true, properties: constantProperties(value),
      });
    } else if (type === 'number' || type === 'string' || type === 'symbol') {
      ArrayPrototypePush(properties, { __proto__: null, name, type, readonly: true });
    }
  }
  return properties;
}

function describe({ modules }) {
  const result = { __proto__: null };
  // Some built-ins are present in the loader but throw when the executable
  // was built without their native dependencies.
  const unavailable = new SafeSet();
  const hiddenGlobals = new SafeSet();
  if (!hasOpenSSL) {
    for (const id of ['crypto', 'crypto/promises', 'https', 'http2', 'tls']) {
      unavailable.add(id);
    }
    for (const name of ['crypto', 'Crypto', 'CryptoKey', 'SubtleCrypto']) {
      hiddenGlobals.add(name);
    }
  }
  if (!hasInspector) {
    unavailable.add('inspector');
    unavailable.add('inspector/promises');
  }
  if (!process.versions.sqlite) { unavailable.add('sqlite'); }
  if (!process.config.variables.node_use_ffi) { unavailable.add('ffi'); }
  if (!process.features.quic) { unavailable.add('quic'); }
  if (!process.features.dtls) { unavailable.add('dtls'); }
  if (!process.versions.igname) { unavailable.add('formats/yaml'); }
  if (!getOptionValue('--experimental-vm-modules')) {
    const experimental = new SafeSet(['Module', 'SourceTextModule', 'SyntheticModule']);
    modules.vm = ArrayPrototypeFilter(modules.vm, (e) => !experimental.has(e.className ?? e.name));
  }
  if (!getOptionValue('--experimental-web-worker')) {
    hiddenGlobals.add('Worker');
  }
  if (!getOptionValue('--experimental-eventsource')) {
    hiddenGlobals.add('EventSource');
  }
  if (!getOptionValue('--experimental-fileapi')) {
    hiddenGlobals.add('FileReader');
    hiddenGlobals.add('FileReaderSync');
    hiddenGlobals.add('ProgressEvent');
  }
  if (getOptionValue('--no-global-navigator')) {
    hiddenGlobals.add('Navigator');
    hiddenGlobals.add('navigator');
  }
  if (!process.versions.sqlite || !getOptionValue('--experimental-webstorage')) {
    hiddenGlobals.add('Storage');
    hiddenGlobals.add('localStorage');
    hiddenGlobals.add('sessionStorage');
  }
  modules.globals = ArrayPrototypeFilter(modules.globals, (e) => !hiddenGlobals.has(e.className ?? e.name));
  // Only inspect documented properties. Reading getters such as stdout
  // would initialize the stream as a side effect of generating types.
  for (const entry of modules.process) {
    // Project declarations can be used by both a parent and an IPC child.
    if (entry.kind === 'method' && (entry.name === 'send' || entry.name === 'disconnect')) {
      entry.optional = true;
    }
    if (entry.signature === 'process.permission' &&
        !getOptionValue('--permission') && !getOptionValue('--permission-audit')) {
      entry.type = 'Object|undefined';
    }
    if (entry.kind === 'property' && !entry.owner && isReadOnly(process, entry.name)) {
      entry.readonly = true;
    }
  }
  const tables = internalBinding('constants');
  // Mirror lib/constants.js without invoking any getters added by modules
  // that happened to load before the declarations were requested.
  const { os, fs, crypto } = tables;
  modules.constants = [];
  for (const table of [os.dlopen, os.errno, os.priority, os.signals, fs, crypto]) {
    for (const { name, type } of constantProperties(table)) {
      ArrayPrototypePush(modules.constants, {
        __proto__: null, name, kind: 'property', signature: `constants.${name}`, type,
      });
    }
  }
  ArrayPrototypePush(modules.perf_hooks, {
    __proto__: null, name: 'constants', kind: 'property', signature: 'perf_hooks.constants', type: 'Object',
    properties: constantProperties(internalBinding('performance').constants),
  });
  for (const id of ['os', 'zlib', 'crypto', 'http2', 'sqlite']) {
    if (unavailable.has(id)) { continue; }
    const entry = ArrayPrototypeFind(modules[id], (item) => item.signature === `${id}.constants`);
    const table = id === 'http2' || id === 'sqlite' ? internalBinding(id).constants : tables[id];
    entry.properties = constantProperties(table, id === 'os');
    if (id === 'crypto') {
      // lib/crypto.js adds this lazy, writable property to the native table.
      ArrayPrototypePush(entry.properties, { __proto__: null, name: 'defaultCipherList', type: 'string' });
    }
  }
  for (const id of ArrayPrototypeSort(BuiltinModule.getAllBuiltinModuleIds())) {
    const name = BuiltinModule.normalizeRequirableId(id);
    if (unavailable.has(name) || StringPrototypeStartsWith(name, 'internal/') || StringPrototypeStartsWith(name, '_')) {
      continue;
    }
    const specifier = `node:${name}`;
    result[specifier] = {
      specifiers: id === specifier ? [specifier] : [specifier, id],
      entries: modules[aliases[name] ?? name] ?? [],
    };
  }
  return { version: process.version, globals: modules.globals, modules: result };
}

function getBuiltinAPI() {
  return describe(JSONParse(getBuiltinApi()));
}

const types = {
  '__proto__': null,
  'any': 'any',
  'integer': 'number',
  'Object': 'object',
  'Function': '((...args: any[]) => unknown)',
  'AsyncGeneratorFunction': '((...args: any[]) => AsyncGenerator<unknown>)',
  'AsyncFunction': '((...args: any[]) => Promise<unknown>)',
  'TypedArray': 'NodeJS.TypedArray',
  'Promise': 'Promise<unknown>',
  'Array': 'unknown[]',
  'Map': 'Map<unknown, unknown>',
  'Set': 'Set<unknown>',
  'AsyncIterable': 'AsyncIterable<unknown>',
  'AsyncIterator': 'AsyncIterableIterator<unknown>',
  'Iterable': 'Iterable<unknown>',
  'Iterator': 'IterableIterator<unknown>',
  'EventEmitter': 'NodeJS.EventEmitter',
  'Stream': 'NodeJS.Stream',
  'Process': 'NodeJS.Process',
  'errors.Error': 'Error',
  'EventTarget': 'EventTarget',
  'EventListener': 'NodeJS.Fetch.EventListenerOrEventListenerObject',
  'zlib options': 'Options',
  'brotli options': 'BrotliOptions',
  'zstd options': 'ZstdOptions',
  'Timeout': 'NodeJS.Timeout',
  'Immediate': 'NodeJS.Immediate',
  'require': 'NodeRequire',
  // vm.SourceTextModule passes an empty object to initializeImportMeta().
  'import.meta': 'Record<string, unknown>',
  'HTTP/2 Raw Headers': 'string[]',
  'HTTP/2 Settings Object': 'Settings',
  'Handle': "import('node:net').Socket | import('node:net').Server | import('node:dgram').Socket",
  'crypto.constants': 'number',
  'os.constants.dlopen': 'number',
  'vm.constants.DONT_CONTEXTIFY': 'typeof constants.DONT_CONTEXTIFY',
  'vm.constants.USE_MAIN_CONTEXT_DEFAULT_LOADER': 'typeof constants.USE_MAIN_CONTEXT_DEFAULT_LOADER',
  'WebAssembly.Instance': 'WebAssembly.Instance',
  'WebAssembly.Memory': 'WebAssembly.Memory',
  'Proxy': 'object',
};

const primitives = new SafeSet([
  'number', 'string', 'symbol', 'boolean', 'bigint', 'object', 'null', 'undefined', 'void', 'never',
  'Error', 'Date', 'Buffer', 'BufferEncoding', 'URL', 'AbortSignal', 'AbortController', 'RegExp', 'DataView',
  'CryptoKey', 'SubtleCrypto', 'Crypto', 'Disposable', 'Headers', 'AggregateError', 'unknown',
  'Float32Array', 'Float64Array', 'Int8Array', 'Int16Array', 'Int32Array', 'Uint16Array',
  'Uint32Array', 'Uint8ClampedArray', 'BigInt64Array', 'BigUint64Array',
  'Uint8Array', 'ArrayBuffer', 'SharedArrayBuffer', 'ArrayBufferView',
]);

function typeName(type, classes, module) {
  if (type === 'Stream' && module === 'stream') { return 'Stream'; }
  if (module === 'stream/consumers' && type === 'ReadableStream') {
    return "globalThis.ReadableStream | import('node:stream/web').ReadableStream";
  }
  if (StringPrototypeEndsWith(type, '[]')) {
    return `${typeName(StringPrototypeSlice(type, 0, -2), classes, module)}[]`;
  }
  if (primitives.has(type) || (StringPrototypeStartsWith(type, "'") && StringPrototypeEndsWith(type, "'"))) {
    return type;
  }
  if (types[type]) {
    return types[type];
  }
  if (classes[module]?.has(type)) {
    return type;
  }
  const source = classes.references[type];
  if (classes[source]?.has(type)) {
    return `import('node:${source}').${type}`;
  }
  const dot = StringPrototypeIndexOf(type, '.');
  const target = dot === -1 ? undefined : StringPrototypeSlice(type, 0, dot);
  const name = StringPrototypeSlice(type, dot + 1);
  if (classes[module]?.has(name) && target === `${StringPrototypeSplit(module, '/')[0]}Promises`) {
    return name;
  }
  if (classes[target]?.has(name)) {
    return `import('node:${target}').${name}`;
  }
  classes.unresolved?.add(`${module}: ${type}`);
  return 'unknown';
}

// Delimiters inside type arguments and callback signatures belong to the
// nested type. A function's return type extends to the end of the union.
function splitTypes(type, separator) {
  if (!StringPrototypeIncludes(type, '<') && !StringPrototypeIncludes(type, '(') &&
      !StringPrototypeIncludes(type, '[')) {
    return StringPrototypeSplit(type, separator);
  }
  const parts = [];
  let depth = 0;
  let start = 0;
  for (let i = 0; i < type.length; i++) {
    const ch = type[i];
    if (ch === '(' || ch === '<' || ch === '[') {
      depth++;
    } else if (ch === '>' && type[i - 1] === '=') {
      if (depth === 0 && (separator === '|' || separator === '=')) { break; }
    } else if (ch === ')' || ch === '>' || ch === ']') {
      depth--;
    } else if (depth === 0 && ch === separator) {
      ArrayPrototypePush(parts, StringPrototypeSlice(type, start, i));
      start = i + 1;
    }
  }
  ArrayPrototypePush(parts, StringPrototypeSlice(type, start));
  return parts;
}

function renderType(type, classes, module, properties, result = false, callbackReturn) {
  if (!type) {
    return 'unknown';
  }
  const parts = ArrayPrototypeMap(splitTypes(type, '|'), (part) => {
    part = StringPrototypeTrim(part);
    if (part === 'HTTP/2 Headers Object' || part === 'HTTP/2 Headers Object[]') {
      const headers = result ? 'IncomingHttpHeaders' : 'OutgoingHttpHeaders';
      return StringPrototypeEndsWith(part, '[]') ? `${headers}[]` : headers;
    }
    if (StringPrototypeIncludes(part, '<') || StringPrototypeIncludes(part, '(') ||
        StringPrototypeStartsWith(part, '[')) {
      return compoundType(part, classes, module, properties, result);
    }
    if (properties && (part === 'Object' || part === 'Object[]' || part === 'Error')) {
      const fields = ArrayPrototypeMap(properties, (field) => {
        const value = field.tsType ?? renderType(field.type, classes, module, field.properties, result, field.returns);
        const comment = field.summary ? `\n  /** ${StringPrototypeReplaceAll(field.summary, '*/', '* /')} */\n  ` : '';
        const modifier = field.readonly ? 'readonly ' : '';
        const optional = field.optional ?? (!result || StringPrototypeEndsWith(field.type, '|undefined'));
        return `${comment}${modifier}${field.name}${optional ? '?' : ''}: ${value}`;
      });
      let shape = `{ ${ArrayPrototypeJoin(fields, '; ')} }`;
      // An explicit disposal call may return a value. The language's
      // `await using` protocol also requires a PromiseLike<void> overload.
      if (ArrayPrototypeSome(properties, (field) => field.name === '[Symbol.asyncDispose]')) {
        shape += ' & AsyncDisposable';
      }
      if (part === 'Error') { return `Error & ${shape}`; }
      return part === 'Object[]' ? `${shape}[]` : shape;
    }
    if ((properties || callbackReturn) && part === 'Function') {
      const args = ArrayPrototypeMap(properties ?? [], (field) => {
        const value = field.tsType ?? renderType(field.type, classes, module, field.properties, true);
        if (field.name === 'err' || field.name === 'error') {
          // File operations can aggregate failures from the operation and
          // close(). The aggregate carries the original error code.
          if (module === 'fs' && ArrayPrototypeEvery(StringPrototypeSplit(value, ' | '),
                                                     (part) => part === 'Error' || part === 'AggregateError')) {
            return `${field.name}: NodeJS.ErrnoException | null`;
          }
          if (value === 'Error') { return `${field.name}: Error | null`; }
        }
        return `${field.name}${field.optional ? '?' : ''}: ${value}`;
      });
      // A synchronous callback that falls through is inferred as returning
      // void, including when the API also accepts an async callback.
      const returns = ArrayPrototypeMap(splitTypes(callbackReturn ?? 'undefined', '|'), (value) => {
        return StringPrototypeTrim(value) === 'undefined' ? 'void' : renderType(value, classes, module);
      });
      return `((${ArrayPrototypeJoin(args, ', ')}) => ${ArrayPrototypeJoin(returns, ' | ')})`;
    }
    return typeName(part, classes, module);
  });
  return ArrayPrototypeIncludes(parts, 'unknown') ? 'unknown' : ArrayPrototypeJoin(parts, ' | ');
}

const generics = new SafeSet([
  'Array', 'ReadonlyArray', 'AsyncIterable', 'AsyncIterator', 'Iterable', 'Iterator',
  'Map', 'Promise', 'Record', 'Set',
]);

function compoundType(type, classes, module, properties, result) {
  if (StringPrototypeStartsWith(type, '(')) {
    const { 0: params, 1: returns } = splitTypes(type, '=');
    if (returns && StringPrototypeStartsWith(returns, '>')) {
      const inner = StringPrototypeSlice(StringPrototypeTrim(params), 1, -1);
      const args = ArrayPrototypeMap(inner ? splitTypes(inner, ',') : [], (param) => {
        const colon = StringPrototypeIndexOf(param, ':');
        const name = StringPrototypeTrim(StringPrototypeSlice(param, 0, colon));
        return `${name}: ${renderType(StringPrototypeSlice(param, colon + 1), classes, module)}`;
      });
      const output = renderType(StringPrototypeSlice(returns, 1), classes, module);
      return `((${ArrayPrototypeJoin(args, ', ')}) => ${output})`;
    }
    if (StringPrototypeEndsWith(type, ')')) {
      return `(${renderType(StringPrototypeSlice(type, 1, -1), classes, module, properties, result)})`;
    }
  }
  if (StringPrototypeEndsWith(type, '[]')) {
    return `${compoundType(StringPrototypeSlice(type, 0, -2), classes, module, properties, result)}[]`;
  }
  if (StringPrototypeStartsWith(type, '[') && StringPrototypeEndsWith(type, ']')) {
    const items = splitTypes(StringPrototypeSlice(type, 1, -1), ',');
    const elements = ArrayPrototypeMap(items, (item) => renderType(item, classes, module, properties, result));
    return `[${ArrayPrototypeJoin(elements, ', ')}]`;
  }
  if (type === 'Promise<undefined>') { return 'Promise<void>'; }
  const start = StringPrototypeIndexOf(type, '<');
  if (start < 1 || !StringPrototypeEndsWith(type, '>')) {
    classes.unresolved?.add(`${module}: ${type}`);
    return 'unknown';
  }
  const base = StringPrototypeTrim(StringPrototypeSlice(type, 0, start));
  const name = base === 'AsyncIterator' ? 'AsyncIterableIterator' :
    generics.has(base) ? base : typeName(base, classes, module);
  if (name === 'unknown') { return name; }
  const params = splitTypes(StringPrototypeSlice(type, start + 1, -1), ',');
  const args = ArrayPrototypeMap(params, (param) => renderType(param, classes, module, properties, result));
  return `${name}<${ArrayPrototypeJoin(args, ', ')}>`;
}

function returnType(entry, classes, module, member) {
  if (entry.returns === 'undefined') {
    return 'void';
  }
  if (entry.yields) {
    const item = renderType(entry.yields, classes, module, entry.returnProperties, true);
    if (entry.className === 'URLSearchParams' || entry.className === 'MIMEParams') {
      return `IteratorObject<${item}, undefined>`;
    }
    const iterator = entry.returns === 'Iterator' ? 'IterableIterator' : 'AsyncIterableIterator';
    return `${iterator}<${item}>`;
  }
  if (entry.resolves) {
    const fields = entry.kind === 'property' ? entry.properties : entry.returnProperties;
    const resolved = entry.resolves === 'undefined' ?
      'void' : renderType(entry.resolves, classes, module, fields, true);
    return `Promise<${resolved}>`;
  }
  if (member && !entry.static && (entry.returns === 'this' || entry.returns === `${module}.${entry.className}` ||
      (entry.className === 'EventEmitter' && entry.returns === entry.className) ||
      (module === 'timers' && entry.returns === entry.className))) {
    return 'this';
  }
  return renderType(entry.returns, classes, module, entry.returnProperties, true);
}

function signatures(parameters, classes, module, event = false) {
  // A tuple cannot have an optional element after a rest element. Split
  // off the optional tail before rendering calls such as pipeline().
  const last = parameters[parameters.length - 1];
  if (last?.optional && !last.rest && ArrayPrototypeSome(parameters, (p) => p.rest)) {
    const prefix = ArrayPrototypeSlice(parameters, 0, -1);
    const variants = signatures(prefix, classes, module, event);
    ArrayPrototypePush(prefix, { __proto__: null, ...last, optional: false });
    ArrayPrototypePushApply(variants, signatures(prefix, classes, module, event));
    return variants;
  }
  // Work from right to left. An optional argument before a required one
  // needs a separate overload, as do independent groups such as [args][, options].
  let variants = [''];
  let following = variants;
  let required = false;
  for (let index = parameters.length - 1; index >= 0; --index) {
    const parameter = parameters[index];
    const name = parameter.name === 'interface' ? 'iface' : parameter.name;
    const type = name === 'ctor' && parameter.type === 'Function' ? 'Function' :
      parameter.tsType ?? renderType(parameter.type, classes, module, parameter.properties, event, parameter.returns);
    if (parameter.rest && index < parameters.length - 1) {
      variants = ArrayPrototypeMap(variants, (suffix) => `...args: [...${name}: (${type})[], ${suffix}]`);
      following = variants;
      required = true;
      continue;
    }
    if (parameter.endGroup) {
      following = variants;
    }
    let arg;
    if (parameter.rest && index === parameters.length - 1) {
      arg = `...${name}: ${parameter.tsType ?? `(${type})[]`}`;
    } else {
      arg = `${name}${parameter.optional && !required ? '?' : ''}: ${type}`;
    }
    variants = ArrayPrototypeMap(variants, (suffix) => (suffix ? `${arg}, ${suffix}` : arg));
    if (parameter.optional && following[0]) {
      const skipped = ArrayPrototypeSlice(following);
      ArrayPrototypePushApply(skipped, variants);
      variants = skipped;
    } else if (!parameter.optional) {
      required = true;
      following = variants;
    }
  }
  return variants;
}

// Only the relationship between arguments and results needs additional
// information. Keep the fields, callback arguments and overload groups from
// the documented signature, including any added in later versions.
function specialize(parameters, name, tsType, optional) {
  return ArrayPrototypeMap(parameters, (p) => (p.name === name ?
    { __proto__: null, ...p, tsType, optional: optional ?? p.optional } : p));
}

function readFileOverloads(entry, options, classes, module, add) {
  const fields = specialize(options.properties, 'buffer', 'ArrayBufferView | ((size: number) => ArrayBufferView)');
  const callback = ArrayPrototypeFind(entry.parameters, (param) => param.name === 'callback');
  for (const data of ['Buffer', 'string', 'string | Buffer']) {
    const encoding = data === 'Buffer' ? 'null' : data === 'string' ? 'BufferEncoding' : 'BufferEncoding | null';
    const properties = specialize(fields, 'encoding', encoding);
    const object = renderType('Object', classes, module, properties);
    let type = object;
    if (data === 'string') {
      type = `BufferEncoding | (${object} & { encoding: BufferEncoding })`;
    } else {
      type += data === 'Buffer' ? ' | null | undefined' : ' | BufferEncoding | null | undefined';
    }
    let params = specialize(entry.parameters, 'options', type, data === 'Buffer');
    if (callback) {
      params = specialize(params, 'callback', `(err: NodeJS.ErrnoException | null, data: ${data}) => void`);
      add(params, 'void');
    } else {
      add(params, entry.returns === 'Promise' ? `Promise<${data}>` : data);
    }
  }
}

function fileSystemOverloads(entry, options, classes, module, add) {
  const { name, parameters } = entry;
  const callback = ArrayPrototypeFind(parameters, (param) => param.name === 'callback');
  const output = callback?.properties?.[1];
  const returns = output?.type ?? entry.resolves ?? entry.returns;
  function variant(optionType, optional, type) {
    const params = specialize(parameters, 'options', optionType, optional);
    if (callback) {
      const fields = specialize(callback.properties, output.name, type);
      const signature = renderType('Function', classes, module, fields);
      add(specialize(params, 'callback', signature), 'void', '', `Promise<${type}>`);
      return;
    }
    const result = entry.returns === 'Promise' ? `Promise<${type}>` : type;
    add(params, result);
  }
  if (name === 'readFile' || name === 'readFileSync') {
    readFileOverloads(entry, options, classes, module, add);
  } else if (returns === 'string|Buffer' && parameters[0].name === 'path') {
    // The readlink, realpath and realpath.native methods use the same encoding rules
    // in the callback, sync and promise APIs.
    variant("'buffer' | { encoding: 'buffer' }", false, 'Buffer');
    variant('BufferEncoding | null | { encoding?: BufferEncoding | null } | undefined', true, 'string');
    variant(renderType(options.type, classes, module, options.properties), false, 'string | Buffer');
  } else if (name === 'glob' || name === 'globSync') {
    const base = renderType(options.type, classes, module, options.properties);
    const dirent = "import('node:fs').Dirent & { name: string }";
    const iterator = entry.returns === 'AsyncIterator';
    variant(`${base} & { withFileTypes?: false }`, true, iterator ? 'AsyncIterableIterator<string>' : 'string[]');
    variant(`${base} & { withFileTypes: true }`, false,
            iterator ? `AsyncIterableIterator<${dirent}>` : `(${dirent})[]`);
    variant(base, false, iterator ? `AsyncIterableIterator<string | (${dirent})>` : `string[] | (${dirent})[]`);
  } else if (returns === 'fs.Stats' || returns === 'fs.StatFs') {
    const base = options.tsType ?? renderType(options.type, classes, module, options.properties);
    const mayBeMissing = ArrayPrototypeSome(options.properties, (field) => field.name === 'throwIfNoEntry');
    const required = mayBeMissing ? '; throwIfNoEntry?: true' : '';
    const info = typeName(returns, classes, module);
    const big = returns === 'fs.Stats' ? "import('node:fs').BigIntStats" : "import('node:fs').BigIntStatsFs";
    variant(`${base} & { bigint?: false${required} }`, true, info);
    variant(`${base} & { bigint: true${required} }`, false, big);
    if (mayBeMissing) {
      variant(`${base} & { throwIfNoEntry?: true }`, false, `${info} | ${big}`);
      variant(`${base} & { bigint?: false }`, false, `${info} | undefined`);
      variant(`${base} & { bigint: true }`, false, `${big} | undefined`);
    }
    variant(base, false, `${info} | ${big}` + (mayBeMissing ? ' | undefined' : ''));
  } else if (name === 'readdir' || name === 'readdirSync') {
    for (const encoding of ['BufferEncoding', "'buffer'"]) {
      const text = encoding === 'BufferEncoding';
      const value = text ? 'string' : 'Buffer';
      const fields = specialize(options.properties, 'encoding', encoding);
      const base = renderType('Object', classes, module, fields);
      const constraint = text ? '' : `encoding: ${encoding}; `;
      variant(`${encoding} | (${base} & { ${constraint}withFileTypes?: false })`, text, `${value}[]`);
      variant(`${base} & { ${constraint}withFileTypes: true }`, false,
              `(import('node:fs').Dirent & { name: ${value} })[]`);
    }
    add(parameters, returnType(entry, classes, module, false));
  } else if (!callback && (name === 'mkdir' || name === 'mkdirSync')) {
    const fields = specialize(options.properties, 'recursive', 'false');
    const noPath = entry.returns === 'Promise' ? 'void' : 'undefined';
    variant(renderType(options.type, classes, module, fields), true, noPath);
    variant(renderType(options.type, classes, module, options.properties), false, 'string | undefined');
  }
}

// Carry the stream's type arguments through the documented callbacks.
// A byte source selects a different controller through its type option.
function streamConstructor(entry, classes, bytes = false) {
  const readable = entry.className === 'ReadableStream';
  const transform = entry.className === 'TransformStream';
  const controller = bytes ? 'ReadableByteStreamController' : 'ReadableStreamDefaultController<R>';
  return ArrayPrototypeMap(entry.parameters, (param) => {
    const chunk = readable ? 'R' : transform ? (param.name === 'readableStrategy' ? 'O' : 'I') : 'W';
    const properties = ArrayPrototypeMap(param.properties, (field) => {
      if (readable && field.name === 'type') {
        return { __proto__: null, ...field, tsType: bytes ? "'bytes'" : 'undefined' };
      }
      if (!field.properties) { return field; }
      let args = specialize(field.properties, 'chunk', chunk);
      if (readable) {
        args = specialize(args, 'controller', controller);
      } else if (transform) {
        args = specialize(args, 'controller', 'TransformStreamDefaultController<O>');
      }
      return { __proto__: null, ...field, properties: args };
    });
    if (bytes && param.name === 'underlyingSource') {
      const type = renderType(param.type, classes, 'stream/web', properties);
      return { __proto__: null, ...param, tsType: `${type} & { type: 'bytes' }`, optional: false };
    }
    return { __proto__: null, ...param, properties };
  });
}

const httpServerGenerics =
  `<Request extends typeof import('node:http').IncomingMessage = typeof import('node:http').IncomingMessage, ` +
  `Response extends new (req: InstanceType<Request>) => import('node:http').ServerResponse = ` +
  `typeof import('node:http').ServerResponse>`;

function overloads(entry, classes, module, member) {
  const { name, returnProperties } = entry;
  let { parameters } = entry;
  if (module === 'child_process') {
    parameters = specialize(parameters, 'args', 'readonly string[]');
  } else if ((module === 'dns' || module === 'dns/promises') && name === 'setServers') {
    parameters = specialize(parameters, 'servers', 'readonly string[]');
  } else if (module === 'fs' && (name === 'readvSync' || name === 'writevSync')) {
    parameters = specialize(parameters, 'buffers', 'readonly ArrayBufferView[]');
  } else if (entry.className === 'TracingChannel') {
    parameters = specialize(parameters, 'context', 'Context');
    parameters = specialize(parameters, 'subscribers', 'TracingChannelSubscribers<Context>');
  }
  const result = returnType(entry, classes, module, member);
  const variants = [];
  function add(params, type, generic = '', promise) {
    ArrayPrototypePush(variants, { __proto__: null, params, type, generic, promise });
  }
  if ((module === 'http' || module === 'https') && name === 'createServer') {
    const options = specialize(parameters, 'options', 'ServerOptions<Request, Response>');
    const listener = "import('node:http').RequestListener<Request, Response>";
    add(specialize(options, 'requestListener', listener), 'Server<Request, Response>', httpServerGenerics);
    return variants;
  }
  if (entry.overloads) {
    for (const variant of entry.overloads) {
      const params = ArrayPrototypeMap(parameters, (param) => {
        const tsType = variant.parameters?.[param.name];
        const required = variant.required && ArrayPrototypeIncludes(variant.required, param.name);
        if (!required && !tsType) { return param; }
        return { __proto__: null, ...param, tsType, optional: !required && param.optional };
      });
      add(params, variant.returns ?? result, variant.generic);
    }
    return variants;
  }
  // Crypto operations with an optional callback return the result only
  // when called synchronously.
  const last = parameters[parameters.length - 1];
  if (module === 'crypto' && last?.name === 'callback' && last.optional &&
      StringPrototypeEndsWith(entry.returns, '|undefined')) {
    const sync = StringPrototypeSlice(entry.returns, 0, -'|undefined'.length);
    add(specialize(parameters, 'callback', 'undefined'), renderType(sync, classes, module, returnProperties, true));
    add(specialize(parameters, 'callback', undefined, false), 'void');
    return variants;
  }
  const reference = returnProperties && ArrayPrototypeFind(returnProperties, (field) => field.reference);
  if (reference) {
    const { 0: input, 1: property } = StringPrototypeSplit(reference.reference, '.');
    const param = ArrayPrototypeFind(parameters, (p) => p.name === input);
    const bound = renderType(reference.type, classes, module);
    let argument = 'T';
    let fallback = '';
    if (property) {
      const fields = specialize(param.properties, property, 'T');
      argument = renderType(param.type, classes, module, fields);
      const field = ArrayPrototypeFind(fields, (p) => p.name === property);
      if (field.defaultType) { fallback = ` = ${renderType(field.defaultType, classes, module)}`; }
    }
    const fields = specialize(returnProperties, reference.name, 'T');
    const value = returnType({ __proto__: null, ...entry, returnProperties: fields }, classes, module, member);
    add(specialize(parameters, input, argument), value, `<T extends ${bound}${fallback}>`);
    return variants;
  }
  if (module === 'stream/web' && entry.kind === 'constructor' &&
      (entry.className === 'ReadableStream' || entry.className === 'WritableStream' ||
       entry.className === 'TransformStream')) {
    add(streamConstructor(entry, classes), result);
    if (entry.className === 'ReadableStream') {
      add(streamConstructor(entry, classes, true), result);
    }
    return variants;
  }
  if (module === 'util' && name === 'format') {
    add(specialize(parameters, 'format', 'unknown', true), result);
    return variants;
  }
  if ((module === 'stream' || module === 'stream/promises') && name === 'pipeline' &&
      parameters[0].name === 'source') {
    const { 0: source, 1: transforms } = parameters;
    // Without transforms the destination receives the source's iterable.
    const direct = [source, ...ArrayPrototypeSlice(parameters, 2)];
    const destination = (input) =>
      `import('node:stream').PipelineDestination<${input}, PromiseLike<Result> | AsyncIterable<any>>`;
    const pipelineResult = module === 'stream/promises' ? 'Promise<Result>' : result;
    const sourceType = "Source extends import('node:stream').PipelineSource<any>";
    const params = specialize(direct, 'source', 'Source');
    add(specialize(params, 'destination', destination('Source')), pipelineResult, `<${sourceType}, Result = void>`);
    const transform = {
      __proto__: null, name: 'transform',
      tsType: "(source: import('node:stream').PipelineSourceArgument<Source>, " +
        'options: { signal: AbortSignal }) => AsyncIterable<Output>',
    };
    const transformed = specialize(params, 'destination', destination('AsyncIterable<Output>'));
    add([params[0], transform, ...ArrayPrototypeSlice(transformed, 1)],
        pipelineResult, `<${sourceType}, Output, Result = void>`);
    // makeAsyncIterable passes a Readable through unchanged to the first
    // function. Subsequent transforms receive the previous stage's output.
    const first = {
      __proto__: null, name: 'transform', type: 'Function', returns: transforms.returns,
      properties: specialize(transforms.properties, 'source', 'Source'),
    };
    add([params[0], first, ...ArrayPrototypeSlice(parameters, 1)],
        result, "<Source extends import('node:stream').Readable>");
  }
  if (entry.className === 'AsyncLocalStorage' && entry.kind === 'constructor') {
    const fields = specialize(parameters[0].properties, 'defaultValue', 'Store');
    add(specialize(parameters, 'options', renderType('Object', classes, module, fields)), result);
    return variants;
  }
  if (module === 'crypto' && entry.returns === 'Buffer | string' &&
      ArrayPrototypeSome(parameters, (p) => p.name === 'outputEncoding')) {
    add(specialize(parameters, 'outputEncoding', 'undefined'), 'Buffer');
    const text = specialize(parameters, 'inputEncoding', 'BufferEncoding | undefined', false);
    add(specialize(text, 'outputEncoding', 'BufferEncoding', false), 'string');
  }
  const options = ArrayPrototypeFind(parameters, (p) => p.name === 'options');
  if (options) {
    if (entry.className === 'BoundSocket' && entry.kind === 'constructor') {
      const fields = specialize(options.properties, 'path', 'Path');
      add(specialize(parameters, 'options', renderType('Object', classes, module, fields)), result);
      return variants;
    }
    if (module === 'crypto' && (name === 'generateKeyPair' || name === 'generateKeyPairSync')) {
      for (const required of [true, false]) {
        const keyType = required ? 'keyof KeyPairRequirements' : 'string';
        const constraint = required ? 'KeyPairOptions & KeyPairRequirements[Type]' : 'KeyPairOptions = {}';
        const generic = `<Type extends ${keyType}, const Options extends ${constraint}>`;
        const type = required ? 'Type' : 'Exclude<Type, keyof KeyPairRequirements>';
        const params = specialize(specialize(parameters, 'type', type), 'options', 'Options', !required);
        if (name === 'generateKeyPairSync') {
          add(params, 'KeyPair<Options>', generic);
        } else {
          const callback = "(err: Error | null, publicKey: KeyPair<Options>['publicKey'], " +
            "privateKey: KeyPair<Options>['privateKey']) => void";
          add(specialize(params, 'callback', callback), result, generic, 'Promise<KeyPair<Options>>');
        }
      }
      return variants;
    }
    if (entry.customPromisify) {
      for (const output of ['string', 'Buffer', 'string | Buffer']) {
        const encoding = output === 'string' ? 'BufferEncoding' :
          output === 'Buffer' ? "'buffer' | null" : 'string | null';
        const optional = output === 'string';
        const type = output === 'string | Buffer' ? options.tsType :
          `${options.tsType} & { encoding${optional ? '?' : ''}: ${encoding} }`;
        const params = specialize(parameters, 'options', type, optional);
        const callback = `(error: ExecException | null, stdout: ${output}, stderr: ${output}) => void`;
        add(specialize(params, 'callback', callback), result, '',
            `Promise<{ stdout: ${output}; stderr: ${output} }> & { child: ChildProcess }`);
      }
      return variants;
    }
    if (module === 'fs' && name === 'watch') {
      for (const value of ['string', 'Buffer']) {
        const text = value === 'string';
        const encoding = text ? 'BufferEncoding' : "'buffer'";
        const fields = specialize(options.properties, 'encoding', encoding);
        const object = renderType('Object', classes, module, fields);
        const type = text ? `${encoding} | ${object}` : `${encoding} | (${object} & { encoding: 'buffer' })`;
        const params = specialize(parameters, 'options', type, text);
        const listener = `(eventType: 'rename' | 'change', filename: ${value} | null) => void`;
        add(specialize(params, 'listener', listener), result);
      }
    }
    if (module === 'fs/promises' || module === 'fs') {
      fileSystemOverloads(entry, options, classes, module, add);
      if (variants.length) { return variants; }
    }
    const base = options.tsType ?? renderType(options.type, classes, module, options.properties);
    function withOptions(constraint, optional, type) {
      add(specialize(parameters, 'options', `(${base}) & { ${constraint} }`, optional), type);
    }
    if (module === 'os' && name === 'userInfo') {
      for (const binary of [false, true]) {
        const fields = ArrayPrototypeMap(returnProperties, (field) => ({
          __proto__: null,
          ...field,
          type: StringPrototypeReplaceAll(field.type, 'string|Buffer', binary ? 'Buffer' : 'string'),
        }));
        withOptions(binary ? "encoding: 'buffer'" : 'encoding?: BufferEncoding', !binary,
                    renderType('Object', classes, module, fields, true));
      }
    }
    if (module === 'zlib') {
      // Sync and callback forms use the same info flag to select the shape.
      const callback = ArrayPrototypeFind(parameters, (p) => p.name === 'callback');
      const fields = callback?.properties?.[1]?.properties ?? returnProperties;
      if (fields && (callback?.properties?.[1]?.type ?? entry.returns) === 'Buffer|Object') {
        const info = renderType('Object', classes, module, fields, true);
        for (const value of [false, true]) {
          const constraint = value ? 'info: true' : 'info?: false';
          const type = value ? info : 'Buffer';
          if (callback) {
            const params = specialize(parameters, 'options', `(${base}) & { ${constraint} }`, !value);
            const args = specialize(callback.properties, 'result', type);
            add(specialize(params, 'callback', renderType('Function', classes, module, args)), result,
                '', `Promise<${type}>`);
          } else {
            withOptions(constraint, !value, type);
          }
        }
      }
    }
    if (module === 'dns/promises' && name === 'lookup' && returnProperties) {
      const address = renderType('Object', classes, module, returnProperties, true);
      withOptions('all: true', false, `Promise<${address}[]>`);
      const single = specialize(options.properties, 'all', 'false');
      add(specialize(parameters, 'options', renderType(options.type, classes, module, single)), `Promise<${address}>`);
    }
    if (module === 'child_process' && name === 'spawn') {
      withOptions(`stdio?: 'pipe'`, true, 'ChildProcessWithoutNullStreams');
    }
    if (module === 'child_process' && (name === 'spawnSync' || name === 'execSync' || name === 'execFileSync')) {
      for (const output of ['Buffer', 'string']) {
        const fields = name === 'spawnSync' ?
          specialize(specialize(returnProperties, 'stdout', output), 'stderr', output) : undefined;
        const encoding = output === 'Buffer' ? `encoding?: 'buffer'` : 'encoding: BufferEncoding';
        withOptions(`stdio?: 'pipe'; ${encoding}`, output === 'Buffer',
                    fields ? renderType('Object', classes, module, fields, true) : output);
      }
    }
    if ((module === 'fs' || module === 'fs/promises') && (name === 'mkdtemp' || name === 'mkdtempSync') &&
        (entry.resolves ?? entry.returns) === 'string|Buffer') {
      const text = entry.resolves ? 'Promise<string>' : 'string';
      const bytes = entry.resolves ? 'Promise<Buffer>' : 'Buffer';
      add(specialize(parameters, 'options', `'buffer' | { encoding: 'buffer' }`, false), bytes);
      add(specialize(specialize(parameters, 'prefix', 'Buffer'), 'options', '{ encoding?: undefined }'), bytes);
      add(specialize(parameters, 'options', 'BufferEncoding | { encoding: BufferEncoding }', false), text);
      const input = specialize(parameters, 'prefix', 'string | URL');
      add(specialize(input, 'options', 'BufferEncoding | { encoding?: BufferEncoding }'), text);
    }
  }
  if (module === 'util' && name === 'parseArgs') {
    const fields = parameters[0].properties;
    const spec = ArrayPrototypeFind(fields, (p) => p.name === 'options');
    const option = renderType('Object', classes, module, spec.properties);
    const generic = `<const Options extends Record<string, ${option} & { type: 'string' | 'boolean' }>, ` +
      'Tokens extends boolean = false>';
    const options = specialize(fields, 'options', 'Options');
    const config = renderType('Object', classes, module, specialize(options, 'tokens', 'Tokens'));
    const values = specialize(returnProperties, 'values', 'ParseArgsValues<Options>');
    const tokens = specialize(values, 'tokens', 'Tokens extends true ? ParseArgsToken[] : undefined');
    const parsed = renderType('Object', classes, module, tokens, true);
    add(specialize(parameters, 'config', config), parsed, generic);
    return variants;
  }
  add(parameters, result);
  return variants;
}

// Reuse the promise API only when the arguments and fulfilled value agree.
// In particular, fs.open() fulfills with a descriptor, not a FileHandle.
const promiseAliases = {
  __proto__: null,
  fs: new SafeSet(['readFile', 'mkdir', 'realpath', 'mkdtemp']),
  dns: new SafeSet([
    'lookup', 'lookupService', 'resolve4', 'resolve6', 'resolveAny', 'resolveCaa', 'resolveMx',
    'resolveNaptr', 'resolveSoa', 'resolveSrv', 'resolveTlsa',
  ]),
  stream: new SafeSet(['finished', 'pipeline']),
  timers: new SafeSet(['setTimeout', 'setImmediate']),
};

function renderPromisify(entry, variants, classes, module) {
  const { name } = entry;
  const source = module === 'globals' ? 'timers' : module;
  const prefix = module === 'globals' ? 'declare ' : '';
  if (promiseAliases[source]?.has(name)) {
    return `${prefix}namespace ${name} { const __promisify__: typeof import('node:${source}/promises').${name}; }`;
  }
  const methods = new SafeSet();
  for (const { params, generic, promise } of variants) {
    const callback = params[params.length - 1];
    if (callback?.name !== 'callback' || callback.tsType === 'undefined') { continue; }
    const fields = callback.properties;
    let type = promise;
    if (module === 'fs' && name === 'exists') {
      // fs.exists has a custom promisifier for its single boolean argument.
      type = 'Promise<boolean>';
    } else if (!type && (fields?.[0]?.name === 'err' || fields?.[0]?.name === 'error')) {
      let result = 'void';
      if (fields.length === 2) {
        result = renderType(fields[1].type, classes, module, fields[1].properties, true);
      } else if (fields.length > 2) {
        const values = ArrayPrototypeSlice(fields, 1);
        if (name === 'write') {
          values[0] = { __proto__: null, ...values[0], name: 'bytesWritten' };
          values[1] = { __proto__: null, ...values[1], name: 'buffer' };
        }
        result = renderType('Object', classes, module, values, true);
      }
      type = `Promise<${result}>`;
    } else if (!type && StringPrototypeStartsWith(callback.type, '(err')) {
      // A discriminated tuple can correlate callback arguments. Read the
      // success value from the documented signature in that case.
      const signature = callback.tsType && StringPrototypeStartsWith(callback.tsType, '(err') ?
        callback.tsType : callback.type;
      const args = StringPrototypeSlice(StringPrototypeTrim(splitTypes(signature, '=')[0]), 1, -1);
      const value = splitTypes(args, ',')[1];
      let result = 'void';
      if (value) {
        const output = StringPrototypeTrim(StringPrototypeSlice(value, StringPrototypeIndexOf(value, ':') + 1));
        result = signature === callback.type ? renderType(output, classes, module) : output;
      }
      type = `Promise<${result}>`;
    }
    if (!type) { continue; }
    for (const args of signatures(ArrayPrototypeSlice(params, 0, -1), classes, module)) {
      methods.add(`    function __promisify__${generic}(${args}): ${type};`);
    }
  }
  if (!methods.size) { return ''; }
  return `namespace ${name} {\n${ArrayPrototypeJoin([...methods], '\n')}\n  }`;
}

function documentation(entry, indent) {
  const { summary, since, deprecated } = entry;
  const lines = [];
  if (summary) {
    ArrayPrototypePush(lines, StringPrototypeReplaceAll(summary, '*/', '* /'));
  }
  for (const param of entry.parameters ?? []) {
    if (param.summary) {
      const name = param.name === 'interface' ? 'iface' : param.name;
      ArrayPrototypePush(lines, `@param ${name} ${StringPrototypeReplaceAll(param.summary, '*/', '* /')}`);
    }
  }
  if (since) {
    ArrayPrototypePush(lines, `@since ${since}`);
  }
  if (deprecated) {
    ArrayPrototypePush(lines, deprecated === true ? '@deprecated' : `@deprecated Since ${deprecated}`);
  }
  if (lines.length === 0) {
    return '';
  }
  const prefix = `\n${indent} * `;
  return `${indent}/**${prefix}${ArrayPrototypeJoin(lines, prefix)}\n${indent} */\n`;
}

const writableExports = new SafeSet([
  'buffer.INSPECT_MAX_BYTES', 'cluster.schedulingPolicy', 'events.captureRejections',
  'events.defaultMaxListeners', 'http.globalAgent', 'https.globalAgent',
  'tls.DEFAULT_CIPHERS', 'tls.DEFAULT_ECDH_CURVE', 'tls.DEFAULT_MAX_VERSION', 'tls.DEFAULT_MIN_VERSION',
]);

function renderMembers(entries, module, classes, declared, member) {
  const indent = member ? '    ' : '  ';
  let result = '';
  const seen = new SafeSet();
  for (const entry of entries) {
    const { name, kind, owner } = entry;
    const prefix = entry.static ? 'static ' : '';
    if (kind === 'event' || kind === 'class' || declared.has(kind === 'constructor' ? kind : prefix + name)) {
      continue;
    }
    if (!member && (owner || entry.className || kind === 'constructor')) {
      continue;
    }
    const lines = [];
    let promisified;
    if (entry.aliasOf && kind === 'method' && !member) {
      ArrayPrototypePush(lines, `const ${name}: typeof ${entry.aliasOf};`);
    } else if (entry.aliasOf && kind === 'property') {
      ArrayPrototypePush(lines, `type ${name} = ${entry.aliasOf};`, `const ${name}: typeof ${entry.aliasOf};`);
    } else if (kind === 'property') {
      let type = entry.values ?
        ArrayPrototypeJoin(ArrayPrototypeMap(entry.values, (value) => `'${value}'`), ' | ') :
        entry.tsType ?? renderType(entry.type, classes, module, entry.properties, true, entry.returns);
      if (entry.resolves) { type = returnType(entry, classes, module, member); }
      if (entry.methods) {
        type = `{\n${renderMembers(entry.methods, module, classes, new SafeSet(), true)}    }`;
        if (entry.className === 'TestContext' && name === 'assert') {
          // An assertion signature requires an explicit type annotation on
          // the receiver. Test callbacks usually infer their context.
          type += " & Omit<typeof import('node:assert'), 'Assert' | 'AssertionError' | 'strict' | 'ok'>" +
            " & { ok(...args: Parameters<typeof import('node:assert').ok>): void }";
        }
      }
      if (entry.className === 'TransformStream') {
        if (name === 'readable') { type = 'ReadableStream<O>'; }
        if (name === 'writable') { type = 'WritableStream<I>'; }
      }
      if (entry.className === 'REPLServer' && name === 'context') { type = 'Record<string, unknown>'; }
      if (module === 'http' && name === 'socket' && entry.type === 'stream.Duplex') {
        // The default socket is a net.Socket, but a custom transport can
        // supply any Duplex.
        type += ` & Partial<import('node:net').Socket>`;
      }
      if (module === 'fs' && (entry.className === 'Stats' || entry.className === 'StatFs')) {
        if (entry.type === 'number|bigint') { type = 'number'; }
        if (entry.type === 'bigint' && StringPrototypeEndsWith(name, 'Ns')) { continue; }
      }
      if (module === 'util' && name === 'defaultOptions') { type = 'InspectOptions'; }
      const modifier = entry.readonly ? 'readonly ' : '';
      const binding = writableExports.has(entry.signature) ? 'let ' : 'const ';
      ArrayPrototypePush(lines, `${member ? prefix + modifier : binding}${name}${entry.optional ? '?' : ''}: ${type};`);
    } else {
      const variants = overloads(entry, classes, module, member);
      for (const { params, type, generic } of variants) {
        for (const args of signatures(params, classes, module)) {
          if (kind === 'constructor') {
            ArrayPrototypePush(lines, `constructor(${args});`);
          } else {
            const optional = entry.optional && member ? '?' : '';
            ArrayPrototypePush(lines, `${member ? prefix : 'function '}${name}${optional}${generic}(${args}): ${type};`);
            // These servers can also be called without new.
            if (!member && name === 'createServer' && constructorFactories[`${module}.Server`] === name) {
              ArrayPrototypePush(lines, `function Server${generic}(${args}): ${type};`);
            }
          }
        }
      }
      if (!member) { promisified = renderPromisify(entry, variants, classes, module); }
    }
    for (const line of lines) {
      if (seen.has(line)) {
        continue;
      }
      seen.add(line);
      result += documentation(entry, indent);
      result += `${indent}${line}\n`;
    }
    if (promisified && !seen.has(promisified)) {
      seen.add(promisified);
      result += `${indent}${promisified}\n`;
    }
  }
  return result;
}

function alias(name, target) {
  // Only modules declared with an export assignment need one on their
  // alias. Other built-ins support export * from 'fs' and similar forms.
  if (target === 'node:assert' || target === 'node:assert/strict' ||
      target === 'node:events' || target === 'node:process' || target === 'node:module' || target === 'node:stream') {
    return `declare module '${name}' {\n  import builtin = require('${target}');\n  export = builtin;\n}\n`;
  }
  const defaultExport = target === 'node:cluster' ? `  export { default } from '${target}';\n` : '';
  return `declare module '${name}' {\n  export * from '${target}';\n${defaultExport}}\n`;
}

// Only reuse factories that forward their arguments to the constructor.
// Other factories transform the arguments or supply an internal token.
const constructorFactories = {
  '__proto__': null,
  'dgram.Socket': 'createSocket',
  'http.ClientRequest': 'request',
  'http.Server': 'createServer',
  'https.Server': 'createServer',
  'readline.Interface': 'createInterface',
  'readline/promises.Interface': 'createInterface',
  'tls.Server': 'createServer',
};

function collectClasses(modules, globals, references, unresolved) {
  const classes = { __proto__: null, references, unresolved };
  for (const id of ObjectKeys(modules)) {
    const names = new SafeMap();
    const module = StringPrototypeSlice(id, 5);
    classes[module] = names;
    for (const entry of modules[id].entries) {
      if (entry.kind === 'class') {
        names.set(entry.name, { __proto__: null, members: [], entry });
      }
    }
    for (const entry of modules[id].entries) {
      const members = names.get(entry.className)?.members;
      if (members) {
        // A property may itself own documented methods, e.g.
        // worker.performance.eventLoopUtilization().
        if (entry.owner && entry.kind === 'method') {
          const property = ArrayPrototypeFind(members, (item) =>
            item.kind === 'property' && item.owner !== entry.owner &&
              (item.name === entry.owner || `${item.owner}.${item.name}` === entry.owner));
          if (property) {
            property.methods ??= [];
            ArrayPrototypePush(property.methods, entry);
            continue;
          }
        }
        ArrayPrototypePush(members, entry);
      }
    }
    // Merged interfaces inherit instance members but not constructors.
    // Keep all factory overloads unless a constructor is already documented.
    for (const { 0: className, 1: { members } } of names) {
      const factory = module === 'zlib' ? `create${className}` : constructorFactories[`${module}.${className}`];
      if (!factory || ArrayPrototypeSome(members, (item) => item.kind === 'constructor')) { continue; }
      for (const method of modules[id].entries) {
        if (method.name !== factory || method.kind !== 'method' || method.className || method.owner) { continue; }
        ArrayPrototypePush(members, {
          __proto__: null, ...method, kind: 'constructor', className, summary: undefined, since: undefined,
        });
      }
    }
  }

  // The encoding APIs are documented on the globals page and re-exported by util.
  for (const entry of globals) {
    if (entry.className === 'TextDecoder' || entry.className === 'TextEncoder') {
      ArrayPrototypePush(classes.util.get(entry.className).members, entry);
    }
  }
  for (const entry of modules['node:console'].entries) {
    if (!entry.className && entry.kind === 'method') {
      const target = entry.aliasOf && ArrayPrototypeFind(modules['node:console'].entries,
                                                         (method) => method.name === entry.aliasOf);
      ArrayPrototypePush(classes.console.get('Console').members, target ?
        { __proto__: null, ...entry, parameters: target.parameters, returns: target.returns } : entry);
    }
  }
  // Mirror Duplex's prototype mixin. A mapped type such as Omit would turn
  // methods into properties, preventing subclasses from overriding _write().
  const duplex = classes.stream.get('Duplex').members;
  const readable = new SafeSet();
  for (const entry of classes.stream.get('Readable').members) {
    if (entry.kind === 'method' || entry.kind === 'property') { readable.add(entry.name); }
  }
  for (const entry of classes.stream.get('Writable').members) {
    if (!entry.static && (entry.kind === 'method' || entry.kind === 'property') && !readable.has(entry.name)) {
      ArrayPrototypePush(duplex, entry);
    }
  }
  const database = classes.sqlite?.get('Database');
  if (database) {
    // database.limits exposes the same fields as the constructor option.
    const ctor = ArrayPrototypeFind(database.members, (entry) => entry.kind === 'constructor');
    const options = ArrayPrototypeFind(ctor.parameters, (param) => param.name === 'options');
    const limits = ArrayPrototypeFind(database.members, (entry) => entry.name === 'limits');
    limits.properties = ArrayPrototypeFind(options.properties, (field) => field.name === 'limits').properties;
  }
  const server = classes.https?.get('Server');
  if (server) {
    for (const entry of classes.http.get('Server').members) {
      if (entry.kind === 'event' && entry.name === 'request') {
        ArrayPrototypePush(server.members, entry);
      }
    }
  }
  return classes;
}

// Use the module declarations for globals that are also module exports.
// When lib.dom is present it already supplies the global constructors.
const webModules = ['url', 'buffer', 'util', 'stream/web', 'worker_threads', 'perf_hooks', 'http'];
const webGenerics = {
  __proto__: null,
  CustomEvent: '<T = any>',
  MessageEvent: '<T = any>',
  ProgressEvent: '<T extends EventTarget = EventTarget>',
  ReadableStream: '<R = any>',
  ReadableStreamDefaultController: '<R = any>',
  ReadableStreamDefaultReader: '<R = any>',
  TransformStream: '<I = any, O = any>',
  TransformStreamDefaultController: '<O = any>',
  WritableStream: '<W = any>',
  WritableStreamDefaultWriter: '<W = any>',
};

// Both lib.dom and lib.webworker declare onmessage. Use a library-specific
// global when only one of them supplies the interface and constructor.
const webMarkers = {
  __proto__: null,
  // The default library includes importScripts without the rest of lib.webworker.
  FileReaderSync: 'WorkerGlobalScope',
  Navigator: 'window',
  Storage: 'window',
};

function globalVariable(name, type) {
  const marker = webMarkers[name] ?? 'onmessage';
  return `declare var ${name}: typeof globalThis extends { ${marker}: unknown; ${name}: infer T } ? T : ${type};\n`;
}

const socketTypes = new SafeSet(['WebSocket', 'CloseEvent', 'MessageEvent', 'ErrorEvent']);

function renderGlobals(classes, { globals }) {
  // Embedders can omit the web bootstrappers. Module signatures still
  // reference the web interfaces, but their constructors are not globals.
  const { noBrowserGlobals } = getEmbedderOptions();
  let output = '';
  for (const entry of globals) {
    const { name } = entry;
    if (entry.kind !== 'class' || name === 'Buffer') {
      continue;
    }
    let target;
    let constructor;
    for (const id of webModules) {
      if (classes[id]?.has(name) && name !== 'Worker') {
        target = `import('node:${id}').${name}`;
        constructor = `typeof ${target}`;
        break;
      }
    }
    if (name === 'Headers' || name === 'Request' || name === 'Response' || name === 'FormData' ||
        name === 'EventSource' || socketTypes.has(name)) {
      target = `NodeJS.Fetch.${name}`;
      constructor = `${target}Constructor`;
    }
    if (classes.events.has(name)) {
      target = `import('node:events').${name}`;
      constructor = name === 'EventTarget' ? 'new () => EventTarget' : `new (type: string, init?: object) => ${name}`;
    }
    if (name === 'FileReader' || name === 'FileReaderSync' || name === 'ProgressEvent') {
      target = `NodeJS.${name}`;
      constructor = `${target}Constructor`;
    }
    if (!target) {
      const members = ArrayPrototypeFilter(globals, (item) => item.className === name);
      if (!members.length) {
        continue;
      }
      const instances = ArrayPrototypeFilter(members, (item) => !item.static && item.kind !== 'constructor');
      const statics = ArrayPrototypeMap(ArrayPrototypeFilter(members, (item) => item.static),
                                        (item) => ({ __proto__: null, ...item, static: false }));
      output += `declare namespace NodeJS {\n  interface ${name}${entry.extends ? ` extends ${entry.extends}` : ''} {\n`;
      output += renderMembers(instances, 'globals', classes, new SafeSet(), true);
      output += `  }\n  interface ${name}Constructor {\n    readonly prototype: ${name};\n`;
      if (name === 'AbortController') {
        output += `    new (): ${name};\n`;
      }
      for (const item of members) {
        if (item.kind === 'constructor') {
          for (const args of signatures(item.parameters, classes, 'globals')) {
            output += `    new (${args}): globalThis.${name};\n`;
          }
        }
      }
      output += renderMembers(statics, 'globals', classes, new SafeSet(), true);
      output += '  }\n}\n';
      target = `NodeJS.${name}`;
      constructor = `${target}Constructor`;
    }
    if (name === 'ProgressEvent') {
      target += '<T>';
    } else if (webGenerics[name] && name !== 'CustomEvent') {
      target += StringPrototypeReplaceAll(webGenerics[name], ' = any', '');
    }
    if (name === 'URLPattern' || name === 'QuotaExceededError') {
      // Some versions of lib.dom predate these interfaces. Check for a
      // property on the corresponding dictionary before using its global.
      const options = name === 'URLPattern' ? 'URLPatternInit' : 'QuotaExceededErrorOptions';
      const key = name === 'URLPattern' ? 'baseURL' : 'quota';
      output += `interface ${options} {}\n`;
      output += `interface ${name} extends NodeJS.WebExtension<${target}, ${options}, '${key}'> {}\n`;
      if (!noBrowserGlobals) {
        output += `declare var ${name}: '${key}' extends keyof ${options} ? ` +
                  `(typeof globalThis extends { ${name}: infer T } ? T : never) : ${constructor};\n`;
      }
      continue;
    }
    // lib.dom and lib.dom.iterable can be selected independently.
    const iterable = name === 'URLSearchParams' ?
      `, Pick<${target}, 'entries' | 'keys' | 'values' | typeof Symbol.iterator>` : '';
    const marker = webMarkers[name] ? `, '${webMarkers[name]}'` : '';
    const instance = `NodeJS.WebInstance<${target}${marker}>`;
    output += `interface ${name}${webGenerics[name] ?? ''} extends ${instance}${iterable} {}\n`;
    if (noBrowserGlobals) { continue; }
    output += documentation(entry, '');
    output += globalVariable(name, constructor);
  }
  output += `interface Performance extends NodeJS.WebInstance<import('node:perf_hooks').Performance> {}\n`;
  output += 'interface RequestInit extends NodeJS.WebInstance<NodeJS.Fetch.RequestInit> {}\n';
  output += 'interface ResponseInit extends NodeJS.WebInstance<NodeJS.Fetch.ResponseInit> {}\n';
  const functions = ArrayPrototypeFilter(globals, (entry) => entry.kind === 'method' && !entry.className &&
    (!noBrowserGlobals || entry.name === 'setImmediate' || entry.name === 'clearImmediate'));
  // The callable NodeRequire interface also describes require.resolve and require.main.
  const declarations = renderMembers(functions, 'globals', classes, new SafeSet(['require']), false);
  output += StringPrototypeReplaceAll(declarations, '  function ', 'declare function ');
  if (noBrowserGlobals) { return output; }
  output += 'declare var console: Console;\n';
  for (const entry of globals) {
    if (entry.type === 'Storage' && entry.kind === 'property') {
      output += documentation(entry, '');
      output += `declare var ${entry.name}: Storage;\n`;
    }
  }
  if (ArrayPrototypeSome(globals, (entry) => entry.name === 'navigator')) {
    output += globalVariable('navigator', 'Navigator');
  }
  if (hasOpenSSL) {
    output += 'declare var crypto: Crypto;\n';
  }
  output += globalVariable('Performance', `typeof import('node:perf_hooks').Performance`);
  output += globalVariable('performance', `typeof import('node:perf_hooks').performance`);
  output += 'declare function fetch(input: string | URL | Request, init?: RequestInit): Promise<Response>;\n';
  return output;
}

function renderBuffer(classes) {
  const buffer = classes.buffer.get('Buffer').members;
  const bufferMethods = ArrayPrototypeFilter(buffer, (entry) => entry.kind === 'method' && !entry.static);
  const inherited = new SafeSet(['entries', 'keys', 'values']);
  let output = 'interface Buffer<Backing extends ArrayBufferLike = ArrayBufferLike> extends Uint8Array<Backing> {\n';
  output += renderMembers(bufferMethods, 'buffer', classes, inherited, true);
  output += '}\n\n';
  const statics = ArrayPrototypeMap(ArrayPrototypeFilter(buffer, (entry) => entry.static),
                                    (entry) => ({ __proto__: null, ...entry, static: false }));
  output += 'interface BufferConstructor {\n';
  output += renderMembers(statics, 'buffer', classes, new SafeSet(), true);
  return output + '}\n\n';
}

function nestedMembers(entries, module) {
  const children = new SafeMap();
  const prefix = `${module}.`;
  for (const entry of entries) {
    if (!entry.owner || entry.className || entry.kind === 'class') { continue; }
    let name = entry.owner;
    if (StringPrototypeStartsWith(name, prefix)) {
      name = StringPrototypeSlice(name, prefix.length);
    } else if (module !== 'test' && module !== 'v8' && module !== 'timers/promises') {
      continue;
    }
    if (!children.has(name)) { children.set(name, []); }
    ArrayPrototypePush(children.get(name), entry);
  }
  return children;
}

function renderProcess(entries, classes, declared) {
  let output = 'declare namespace NodeJS {\n  interface Process {\n';
  output += renderListeners(entries, 'process', classes, false);
  for (const { 0: name, 1: members } of nestedMembers(entries, 'process')) {
    if (declared.has(name)) {
      continue;
    }
    const parent = ArrayPrototypeFilter(entries, (entry) => entry.name === name && !entry.owner);
    if (parent.length) {
      output += documentation(parent[0], '    ');
    }
    let base = '';
    if (name === 'stdin') { base = 'ReadStream & '; }
    if (name === 'stdout' || name === 'stderr') { base = 'ProcessWriteStream & '; }
    output += `    ${isReadOnly(process, name) ? 'readonly ' : ''}${name}: ${base}{\n`;
    for (const entry of parent) {
      if (entry.kind === 'method') {
        for (const { params, type, generic } of overloads(entry, classes, 'process', false)) {
          for (const args of signatures(params, classes, 'process')) {
            output += `      ${generic}(${args}): ${type};\n`;
          }
        }
      }
    }
    output += renderMembers(members, 'process', classes, new SafeSet(), true);
    const optional = StringPrototypeEndsWith(parent[0]?.type ?? '', '|undefined');
    output += optional ? '    } | undefined;\n' : '    };\n';
    declared.add(name);
  }
  output += renderMembers(ArrayPrototypeFilter(entries, (entry) => !entry.owner), 'process', classes, declared, true);
  return output + '  }\n}\n';
}

function renderListeners(members, module, classes, httpServer) {
  const events = ArrayPrototypeFilter(members, (e) => e.kind === 'event' && e.parameters);
  if (events.length === 0) { return ''; }
  let output = '';
  const emitter = classes.events.get('EventEmitter').members;
  for (const method of emitter) {
    if (method.name !== 'on' && method.name !== 'once') { continue; }
    for (const event of events) {
      let parameters = event.parameters;
      if (httpServer) {
        parameters = ArrayPrototypeMap(parameters, (p) => {
          if (p.type === 'http.IncomingMessage') { return { __proto__: null, ...p, tsType: 'InstanceType<Request>' }; }
          if (p.type === 'http.ServerResponse') {
            const tsType = "InstanceType<Response> & import('node:http').ServerResponse<InstanceType<Request>>";
            return { __proto__: null, ...p, tsType };
          }
          return p;
        });
      } else if (event.className === 'Http2Session' && event.name === 'stream') {
        parameters = specialize(parameters, 'stream',
                                'this extends ServerHttp2Session ? ServerHttp2Stream : ' +
                                'this extends ClientHttp2Session ? ClientHttp2Stream : Http2Stream');
      }
      const params = signatures(parameters, classes, module, true)[0];
      output += documentation(event, '    ');
      output += `    ${method.name}(eventName: '${event.name}', listener: (${params}) => void): this;\n`;
    }
    // Subclasses accept custom events without EventEmitter's generic event map.
    const fallback = { __proto__: null, ...method, overloads: undefined, returns: 'this' };
    output += renderMembers([fallback], 'events', classes, new SafeSet(), true);
  }
  return output;
}

// Give frequently referenced option bags stable public names. Their fields
// come from the same entries used for the corresponding call signatures.
const optionInterfaces = {
  '__proto__': null,
  'child_process.exec': ['ExecOptions'],
  'child_process.execFile': ['ExecFileOptions'],
  'child_process.execSync': ['ExecSyncOptions'],
  'child_process.execFileSync': ['ExecFileSyncOptions'],
  'child_process.fork': ['ForkOptions'],
  'child_process.spawn': ['SpawnOptions'],
  'child_process.spawnSync': ['SpawnSyncOptions'],
  'crypto.generateKeyPair': ['KeyPairOptions'],
  'crypto.generateKeyPairSync': ['KeyPairOptions'],
  'crypto.hash': ['HashOptions'],
  'dns.lookup': ['LookupOptions'],
  'fs.statSync': ['StatOptions'],
  'http.Agent': ['AgentOptions'],
  'http.request': ['ClientRequestArgs'],
  'http.createServer': ['ServerOptions'],
  'https.Agent': ['AgentOptions', 'http.AgentOptions, tls.ConnectionOptions'],
  'http2.connect': ['ClientSessionOptions', 'tls.SecureContextOptions'],
  'http2.createServer': ['ServerOptions', 'net.ServerOpts'],
  'http2.createSecureServer': ['SecureServerOptions', 'tls.TlsOptions'],
  'net.listen': ['ListenOptions'],
  'net.Socket': ['SocketConstructorOpts'],
  'net.connect': ['ConnectOptions'],
  'net.createServer': ['ServerOpts'],
  'readline.createInterface': ['ReadLineOptions'],
  'stream.Readable': ['ReadableOptions'],
  'stream.Writable': ['WritableOptions'],
  'stream.Duplex': ['DuplexOptions', 'ReadableOptions, WritableOptions'],
  'stream.Transform': ['TransformOptions', 'DuplexOptions'],
  'test.test': ['TestOptions'],
  'tls.connect': ['ConnectionOptions', 'SecureContextOptions'],
  'tls.createSecureContext': ['SecureContextOptions'],
  'tls.createServer': ['TlsOptions', 'SecureContextOptions'],
  'timers/promises.setTimeout': ['TimerOptions'],
  'timers/promises.setImmediate': ['TimerOptions'],
  'timers/promises.setInterval': ['TimerOptions'],
  'util.inspect': ['InspectOptions'],
  'worker_threads.Worker': ['WorkerOptions'],
};

function renderOptions(entries, module, classes) {
  let output = '';
  const seen = new SafeSet();
  for (const entry of entries) {
    if (!entry.parameters) { continue; }
    const options = ArrayPrototypeFind(entry.parameters, (p) => p.name === 'options');
    if (!options) { continue; }
    const nameOrOwner = module === 'test' && !entry.className ? entry.owner ?? entry.name : entry.name;
    const key = `${module}.${nameOrOwner}`;
    if (key === 'test.test' || key === 'test.suite') {
      const callback = key === 'test.test' ? 'TestFunction' : '(context: SuiteContext) => unknown';
      entry.parameters = specialize(entry.parameters, 'fn', callback);
    }
    const definition = optionInterfaces[key];
    if (!definition) {
      if (key === 'test.suite') {
        options.tsType = 'TestOptions';
      } else if (key === 'stream.PassThrough') {
        options.tsType = 'TransformOptions & ThisType<PassThrough>';
      } else if (key === 'http.get') {
        options.tsType = 'ClientRequestArgs';
      } else if (key === 'https.createServer') {
        options.tsType = 'ServerOptions';
      } else if (key === 'https.get' || key === 'https.request') {
        options.tsType = 'string | URL | RequestOptions';
      } else if (key === 'net.createConnection') {
        options.tsType = 'NetConnectOpts';
      } else if (key === 'net/promises.connect') {
        options.tsType = "import('node:net').NetConnectOpts";
      } else if (key === 'net/promises.listen') {
        const own = renderType(options.type, classes, module, options.properties);
        options.tsType = `import('node:net').ListenOptions & import('node:net').ServerOpts & ${own}`;
      }
      continue;
    }
    const { 0: name, 1: base } = definition;
    if (!options.properties && !seen.has(name)) { continue; }
    options.tsType = name;
    if (key === 'net.connect') { options.tsType = 'NetConnectOpts'; }
    if (module === 'stream' && entry.kind === 'constructor') {
      options.tsType += ` & ThisType<${entry.className}>`;
    }
    if (seen.has(name)) { continue; }
    seen.add(name);
    const generic = key === 'http.createServer' ? httpServerGenerics : '';
    output += `  interface ${name}${generic}${base ? ` extends ${base}` : ''} {\n`;
    for (const field of options.properties) {
      // A spread such as ...options refers to the inherited fields.
      if (field.rest && base) { continue; }
      let type = renderType(field.type, classes, module, field.properties, false, field.returns);
      if (key === 'http.createServer' && field.name === 'IncomingMessage') {
        type = 'Request';
      } else if (key === 'http.createServer' && field.name === 'ServerResponse') {
        type = 'Response';
      } else if ((name === 'ServerOptions' || name === 'SecureServerOptions') &&
          (field.name === 'Http1IncomingMessage' || field.name === 'Http1ServerResponse' ||
           field.name === 'Http2ServerRequest' || field.name === 'Http2ServerResponse')) {
        type = `typeof ${type}`;
      } else if (name === 'ConnectionOptions' && field.name === 'checkServerIdentity') {
        type = '(servername: string, cert: DetailedPeerCertificate) => Error | null | undefined';
      } else if (name === 'ClientRequestArgs' && field.name === 'headers') {
        type = 'OutgoingHttpHeaders | readonly string[]';
      } else if (name === 'TestOptions' && field.name === 'fn') {
        type = 'TestFunction';
      } else if (name === 'KeyPairOptions' && StringPrototypeEndsWith(field.name, 'KeyEncoding')) {
        type = 'KeyExportOptions';
      } else if (module === 'child_process' && field.name === 'stdio') {
        type = 'StdioOptions | null';
      } else if (module === 'child_process' && field.name === 'encoding') {
        type = 'string | null';
      } else if (name === 'TransformOptions' && field.name === 'transform') {
        type = '(chunk: any, encoding: BufferEncoding, callback: TransformCallback) => void';
      } else if (name === 'TransformOptions' && field.name === 'flush') {
        type = '(callback: TransformCallback) => void';
      }
      output += documentation(field, '    ');
      output += `    ${field.name}${field.optional === false ? '' : '?'}: ${type};\n`;
    }
    output += '  }\n';
  }
  return output;
}

function renderModule(id, entries, classes, data) {
  const name = StringPrototypeSlice(id, 5);
  if (aliases[name]) {
    return alias(id, `node:${aliases[name]}`);
  }
  const declared = new SafeSet(data.declared[name]);
  let output = '';
  const constructor = ArrayPrototypeFind(entries, (entry) => entry.moduleExports);
  if (data.overrides[name] && !constructor && name !== 'test' && name !== 'events') {
    output += `declare module '${id}' {\n${data.overrides[name]}}\n`;
  }
  if (name === 'process') {
    return output + renderProcess(entries, classes, declared);
  }
  output += `declare module '${id}' {\n`;
  const importOffset = output.length;
  const options = renderOptions(entries, name, classes);
  if (constructor) {
    // The constructor itself is the CommonJS export. Merge the namespace
    // with it so named imports, default imports and require share one type.
    const type = constructor.name;
    if (name === 'module') { output += data.overrides.module; }
    if (constructor.extends) {
      output += `  interface ${type} extends ${typeName(constructor.extends, classes, name)} {}\n`;
    }
    output += documentation(constructor, '  ');
    output += data.classes[`${name}.${type}`];
    output += renderMembers(classes[name].get(type).members, name, classes, new SafeSet(), true);
    output += `  }\n  namespace ${type} {\n`;
    output += `    const ${type}: typeof import('${id}');\n    type ${type} = import('${id}');\n`;
    if (name === 'stream') { output += data.overrides.stream; }
    declared.add(type);
  }
  if (name === 'test') {
    // module.exports is the test function itself. Merge it with the namespace
    // so both import = require() and named imports use the same signatures.
    const callable = ArrayPrototypeFilter(entries, (e) => e.name === 'test' && !e.className && !e.owner);
    output += '  import TestOptions = test.TestOptions;\n  import TestFunction = test.TestFunction;\n';
    output += renderMembers(callable, name, classes, declared, false);
    output += `  namespace test {\n    const test: typeof import('node:test');\n${data.overrides.test}`;
    declared.add('test');
  }
  if (name === 'cluster') {
    // EventEmitter methods are inherited, so only the default export and
    // require() include them. They are not named ESM exports.
    const events = ArrayPrototypeFilter(entries, (e) => !e.className);
    output += '  interface Cluster extends NodeJS.EventEmitter {\n';
    output += renderListeners(events, name, classes, false);
    output += '  }\n';
    output += `  const cluster: Cluster & Omit<typeof import('node:cluster'), 'default'>;\n`;
    output += `  export default cluster;\n}\ndeclare module '${id}' {\n`;
  }
  output += options;
  for (const submodule of ['promises', 'types']) {
    if (name !== 'inspector' && classes[`${name}/${submodule}`]) {
      output += `  const ${submodule}: typeof import('${id}/${submodule}');\n`;
      declared.add(submodule);
    }
  }
  if (name === 'assert') {
    declared.add('assert');
    declared.add('ok');
    declared.add('fail');
    output += '  function assert(value: unknown, message?: string | Error): asserts value;\n';
    output += '  namespace assert {\n    const strict: typeof assert;\n';
    output += '    function ok(value: unknown, message?: string | Error): asserts value;\n';
    output += '    function fail(message?: string | Error): never;\n';
    output += '    function fail(actual: unknown, expected: unknown, message?: string | Error, ' +
              'operator?: string, stackStartFn?: Function): never;\n';
  }
  const imports = new SafeSet();
  if (name === 'https' || name === 'http2') {
    imports.add('tls');
  }
  for (const { 0: className, 1: { members, entry } } of classes[name]) {
    if (declared.has(className)) {
      continue;
    }
    const key = `${name}.${className}`;
    if (entry.typeOnly && entry.type === 'Function') {
      const callback = renderType('Function', classes, name, entry.parameters);
      output += documentation(entry, '  ');
      output += `  type ${className} = ${callback};\n`;
      continue;
    }
    if (entry.typeOnly && entry.owner && StringPrototypeIncludes(className, '.')) {
      const nested = StringPrototypeSlice(className, entry.owner.length + 1);
      output += `  namespace ${entry.owner} {\n`;
      output += documentation(entry, '    ');
      output += `    interface ${nested} {\n`;
      output += renderMembers(members, name, classes, new SafeSet(), true);
      output += '    }\n  }\n';
      continue;
    }
    if (name === 'http' && socketTypes.has(className)) {
      const generic = className === 'MessageEvent' ? '<T = any>' : '';
      const argument = generic ? '<T>' : '';
      output += documentation(entry, '  ');
      output += `  type ${className}${generic} = NodeJS.Fetch.${className}${argument};\n`;
      output += `  const ${className}: NodeJS.Fetch.${className}Constructor;\n`;
      continue;
    }
    const existing = new SafeSet(data.declared[key]);
    const httpServer = className === 'Server' && (name === 'http' || name === 'https');
    const sharedServer = key === 'net.Server' || key === 'tls.Server';
    const listeners = entry.extends && entry.extends !== 'EventTarget' ?
      renderListeners(members, name, classes, httpServer) : '';
    if (entry.extends) {
      let parent = typeName(entry.extends, classes, name);
      let base = classes[name].get(entry.extends);
      if (StringPrototypeStartsWith(parent, 'import(')) {
        const qualified = StringPrototypeSplit(entry.extends, '.');
        const target = classes.references[entry.extends] ?? qualified[0];
        const type = qualified[1] ?? entry.extends;
        base = classes[target].get(type);
        parent = type;
        if (target !== name) {
          if (!imports.has(target)) {
            imports.add(target);
          }
          parent = `${target}.${type}`;
        }
      }
      if (parent !== 'unknown') {
        if (base) {
          for (const child of members) {
            // Some headings simply refer to the parent's full set of overloads.
            if (child.kind === 'method' && !child.static && child.parameters.length === 0 &&
                (child.inherited || !child.returns || (child.returns === 'Object' && !child.returnProperties)) &&
                ArrayPrototypeSome(base.members, (item) => item.kind === 'method' && item.name === child.name)) {
              existing.add(child.name);
            }
          }
        }
        // HTTP/2 servers return void from close(). Share the rest of the
        // server API through ordinary inheritance so methods retain their
        // polymorphic this and can be overridden in subclasses.
        if (key === 'tls.Server' ||
            (name === 'http2' && (className === 'Http2Server' || className === 'Http2SecureServer'))) {
          parent += 'Base';
        }
        if (sharedServer) {
          output += `  interface ServerBase extends ${parent} {\n`;
          output += listeners;
          const inherited = ArrayPrototypeFilter(members, (item) => !item.static);
          output += renderMembers(inherited, name, classes, new SafeSet([...existing, 'constructor', 'close']), true);
          output += '  }\n';
          parent = 'ServerBase';
        }
        output += `  interface ${className} extends ${parent} {}\n`;
      }
    }
    output += documentation(entry, '  ');
    let generic = httpServer ? httpServerGenerics : '';
    if (name === 'stream/web' && webGenerics[className]) {
      generic = webGenerics[className];
    }
    if (className === 'MockFunctionContext') {
      generic = '<Fn extends (...args: any[]) => unknown = (...args: any[]) => unknown>';
    }
    if (className === 'TracingChannel') { generic = '<Context = Record<string, any>>'; }
    if (name === 'assert' && className === 'Assert') {
      output += "  interface Assert extends Omit<typeof assert, 'strict' | 'Assert' | 'AssertionError'> {}\n";
    }
    output += data.classes[key] ?? `  ${entry.typeOnly ? 'interface' : 'class'} ${className}${generic} {\n`;
    if (!sharedServer) { output += listeners; }
    if (entry.properties) {
      for (const field of entry.properties) {
        const optional = entry.type === 'Object' ? '' : '?';
        output += `    ${field.name}${optional}: ${renderType(field.type, classes, name, field.properties)};\n`;
      }
    }
    const own = sharedServer ?
      ArrayPrototypeFilter(members, (item) => item.static || item.kind === 'constructor' || item.name === 'close') :
      members;
    output += renderMembers(own, name, classes, existing, true);
    output += '  }\n';
    if (name === 'events' && className === 'EventEmitter') {
      output += `  namespace EventEmitter {\n${data.overrides.events}`;
      output += `    const EventEmitter: typeof import('node:events');\n`;
      output += '    type EventEmitter<Events extends Record<keyof Events, any[]> = ' +
                `Record<string | symbol, any[]>> = import('node:events')<Events>;\n`;
    }
  }
  for (const { 0: owner, 1: members } of nestedMembers(entries, name)) {
    if (name === 'test' && ArrayPrototypeSome(entries, (entry) => entry.name === owner && entry.aliasOf)) {
      continue;
    }
    if (declared.has(owner) && !ArrayPrototypeSome(entries, (e) => e.kind === 'method' && e.name === owner)) {
      continue;
    }
    const nested = ArrayPrototypeMap(members, (item) => ({ __proto__: null, ...item, owner: undefined }));
    if (name === 'test' && owner === 'test') {
      output += renderMembers(nested, name, classes, new SafeSet(), false);
      continue;
    }
    output += `  namespace ${owner} {\n`;
    output += renderMembers(nested, name, classes, new SafeSet(), false);
    output += '  }\n';
    if (ArrayPrototypeSome(entries, (e) => e.kind === 'property' && e.name === owner)) { declared.add(owner); }
  }
  output += renderMembers(entries, name, classes, declared, false);
  if (constructor || name === 'assert' || name === 'test') {
    output += `  }\n  export = ${constructor?.name ?? name};\n`;
  } else if (name === 'events') {
    output += '  }\n  export = EventEmitter;\n';
  }
  // A callable module can contain a nested namespace. External imports
  // are only legal directly inside the ambient module.
  if (imports.size) {
    let preamble = '';
    for (const target of imports) {
      preamble += `  import type * as ${target} from 'node:${target}';\n`;
    }
    output = StringPrototypeSlice(output, 0, importOffset) + preamble + StringPrototypeSlice(output, importOffset);
  }
  return output + '}\n';
}

// A checksum travels with the file so an interrupted update cannot leave the
// declaration and its edit detection data out of sync.
function checksum(source) {
  return `// Node.js declaration CRC32: ${crc32String(source, 0)}\n`;
}

function isGenerated(source) {
  if (!StringPrototypeStartsWith(source, '// Generated by Node.js ')) { return false; }
  const index = StringPrototypeLastIndexOf(source, '// Node.js declaration CRC32: ');
  return index > 0 && StringPrototypeSlice(source, index) === checksum(StringPrototypeSlice(source, 0, index));
}

let declarations;
function getBuiltinTypes() {
  if (declarations !== undefined) {
    return declarations;
  }
  declarations = generateTypes();
  return declarations;
}

function generateTypes(unresolved) {
  const data = JSONParse(getBuiltinApi(), (key, value) => {
    if (value !== null && typeof value === 'object' && !ArrayIsArray(value)) {
      ObjectSetPrototypeOf(value, null);
    }
    return value;
  });
  const { modules, version } = describe(data);
  const classes = collectClasses(modules, data.modules.globals, data.references, unresolved);
  let output = `// Generated by Node.js ${version} using --print-types.\n\n${data.globalDeclarations}`;
  output += renderBuffer(classes);
  output += renderGlobals(classes, data.modules);
  let imports = '';
  for (const id of ObjectKeys(modules)) {
    const { entries, specifiers } = modules[id];
    output += renderModule(id, entries, classes, data);
    for (const specifier of specifiers) {
      if (specifier !== id) {
        output += alias(specifier, id);
      }
      const property = id === 'node:cluster' ? '.default' : '';
      imports += `    '${specifier}': typeof import('${id}')${property};\n`;
    }
    output += '\n';
  }
  output += `declare namespace NodeJS {\n  interface BuiltinModules {\n${imports}  }\n}\n`;
  return output + checksum(output);
}

module.exports = { getBuiltinAPI, getBuiltinTypes, generateTypes, isGenerated };
