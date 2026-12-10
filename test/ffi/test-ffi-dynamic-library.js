// Flags: --expose-gc --allow-natives-syntax
'use strict';
const common = require('../common');
common.skipIfFFIMissing();
const { gcUntil } = require('../common/gc');
const assert = require('node:assert');
const { endianness } = require('node:os');
const { test } = require('node:test');
const vm = require('node:vm');
const ffi = require('node:ffi');
const { fixtureSymbols, libraryPath } = require('./ffi-test-common');

test('dlopen without definitions returns empty function map', () => {
  const { lib, functions } = ffi.dlopen(libraryPath);

  try {
    assert.ok(lib instanceof ffi.DynamicLibrary);
    assert.strictEqual(lib.path, libraryPath);
    assert.strictEqual(typeof functions, 'object');
    assert.strictEqual(Object.keys(functions).length, 0);
    assert.strictEqual(Object.getPrototypeOf(functions), null);
  } finally {
    lib.close();
  }
});

test('dlopen resolves symbols from the current process with null path', {
  skip: common.isWindows,
}, () => {
  const { lib, functions } = ffi.dlopen(null, {
    uv_os_getpid: { return: 'i32', arguments: [] },
  });

  try {
    assert.ok(lib instanceof ffi.DynamicLibrary);
    assert.strictEqual(functions.uv_os_getpid(), process.pid);
  } finally {
    lib.close();
  }
});

test('dlopen resolves functions from definitions', () => {
  const { lib, functions } = ffi.dlopen(libraryPath, {
    add_i32: fixtureSymbols.add_i32,
    add_f32: { return: 'f32', arguments: ['f32', 'f32'] },
    add_u64: { return: 'u64', arguments: ['u64', 'u64'] },
  });

  try {
    assert.ok(lib instanceof ffi.DynamicLibrary);
    assert.strictEqual(lib.path, libraryPath);
    assert.strictEqual(functions.add_i32(10, 32), 42);
    assert.strictEqual(functions.add_f32(1.25, 2.75), 4);
    assert.strictEqual(functions.add_u64(20n, 22n), 42n);
    assert.strictEqual(functions.add_i32.name, 'add_i32');
    // Shared-buffer wrapper sets `length` to the FFI signature's arity
    // (see `inheritMetadata` in lib/internal/ffi-shared-buffer.js). The raw
    // native function has length 0, but the wrapper exposes the parameter
    // count so `fn.length` is useful for introspection. The shared-buffer
    // wrapper is disabled on big-endian hosts.
    assert.strictEqual(
      functions.add_i32.length,
      endianness() === 'BE' ? 0 : 2);
    assert.strictEqual(typeof functions.add_i32.pointer, 'bigint');
    assert.strictEqual(Object.getPrototypeOf(functions), null);
  } finally {
    lib.close();
  }
});

test('FFI functions are not constructible', () => {
  const { lib, functions } = ffi.dlopen(libraryPath, {
    add_i32: fixtureSymbols.add_i32,
    multiply_f64: fixtureSymbols.multiply_f64,
  });

  try {
    assert.strictEqual(Object.hasOwn(functions.add_i32, 'prototype'), false);
    assert.strictEqual(
      Object.hasOwn(functions.multiply_f64, 'prototype'), false);
    assert.throws(
      () => Reflect.construct(functions.add_i32, [20, 22]),
      TypeError);
    assert.throws(
      () => Reflect.construct(functions.multiply_f64, [6, 7]),
      TypeError);
  } finally {
    lib.close();
  }
});

test('DynamicLibrary exposes functions and symbols', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    // An inherited non-writable `pointer` must not shadow the address.
    Object.defineProperty(Function.prototype, 'pointer', {
      value: 1, writable: false, configurable: true,
    });
    const addI32 = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    const addU64 = lib.getFunction('add_u64', {
      return: 'u64',
      arguments: ['u64', 'u64'],
    });
    delete Function.prototype.pointer;
    const addI32Ptr = lib.getSymbol('add_i32');

    assert.strictEqual(addI32(20, 22), 42);
    assert.strictEqual(addU64(2n, 40n), 42n);
    assert.strictEqual(ffi.dlsym(lib, 'add_i32'), addI32Ptr);
    assert.strictEqual(addI32.pointer, addI32Ptr);

    const functions = lib.getFunctions({
      add_f32: { return: 'f32', arguments: ['f32', 'f32'] },
      add_i64: { return: 'i64', arguments: ['i64', 'i64'] },
    });

    assert.strictEqual(functions.add_f32(10, 32), 42);
    assert.strictEqual(functions.add_i64(21n, 21n), 42n);

    const symbols = lib.getSymbols();
    assert.strictEqual(Object.getPrototypeOf(functions), null);
    assert.strictEqual(Object.getPrototypeOf(symbols), null);
    assert.strictEqual(symbols.add_i32, addI32Ptr);
    assert.strictEqual(symbols.add_u64, addU64.pointer);
    assert.strictEqual(lib.symbols.add_i32, addI32Ptr);
    assert.strictEqual(lib.functions.add_i64.pointer, functions.add_i64.pointer);
  } finally {
    ffi.dlclose(lib);
  }
});

test('DynamicLibrary getters reject incompatible receivers', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    const invalidGets = [
      () => Reflect.get(lib, 'path', {}),
      () => Reflect.get(lib, 'symbols', {}),
      () => Reflect.get(ffi.DynamicLibrary.prototype, 'functions', {}),
    ];

    for (const invalidGet of invalidGets) {
      assert.throws(invalidGet, TypeError);
    }
  } finally {
    lib.close();
  }
});

test('DynamicLibrary evaluates function signatures once', () => {
  function makeChangingSignature() {
    const reads = { arguments: 0, return: 0 };
    return {
      reads,
      signature: {
        get arguments() {
          reads.arguments++;
          return reads.arguments === 1 ?
            Array(8).fill('i32') : ['i32'];
        },
        get return() {
          reads.return++;
          return 'i32';
        },
      },
    };
  }

  {
    const lib = new ffi.DynamicLibrary(libraryPath);
    const { reads, signature } = makeChangingSignature();

    try {
      const fn = lib.getFunction('sum_8_i32', signature);
      assert.strictEqual(fn(1, 2, 3, 4, 5, 6, 7, 8), 36);
      assert.deepStrictEqual(reads, { arguments: 1, return: 1 });
    } finally {
      lib.close();
    }
  }

  {
    const lib = new ffi.DynamicLibrary(libraryPath);
    const { reads, signature } = makeChangingSignature();
    let definitionReads = 0;
    const definitions = {
      get sum_8_i32() {
        definitionReads++;
        return signature;
      },
    };

    try {
      const { sum_8_i32: fn } = lib.getFunctions(definitions);
      assert.strictEqual(fn(1, 2, 3, 4, 5, 6, 7, 8), 36);
      assert.strictEqual(definitionReads, 1);
      assert.deepStrictEqual(reads, { arguments: 1, return: 1 });
    } finally {
      lib.close();
    }
  }
});

test('getFunction caches signatures consistently', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    const addI32 = lib.getFunction('add_i32', fixtureSymbols.add_i32);

    assert.strictEqual(
      lib.getFunction('add_i32', fixtureSymbols.add_i32).pointer,
      addI32.pointer,
    );

    assert.throws(() => {
      lib.getFunction('add_i32', { arguments: ['u32', 'u32'], return: 'u32' });
    }, /already requested with a different signature/);
  } finally {
    lib.close();
  }
});

test('getFunctions rejects a signature changed by a getter', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);
  const conflicting = { arguments: ['f64', 'f64'], return: 'f64' };

  try {
    let fn;
    assert.throws(() => {
      lib.getFunctions({
        add_i32: fixtureSymbols.add_i32,
        get add_i64() {
          fn = lib.getFunction('add_i32', conflicting);
          return fixtureSymbols.add_i64;
        },
      });
    }, {
      code: 'ERR_INVALID_ARG_VALUE',
      message: /Function add_i32 was already requested with a different signature/,
    });

    // The rejected call must not cache any of its own entries.
    assert.deepStrictEqual(Object.keys(lib.functions), ['add_i32']);
    assert.strictEqual(lib.getFunction('add_i32', conflicting), fn);
  } finally {
    lib.close();
  }
});

test('getFunctions accepts a matching signature requested by a getter', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    let fn;
    const functions = lib.getFunctions({
      add_i32: fixtureSymbols.add_i32,
      get add_i64() {
        fn = lib.getFunction('add_i32', fixtureSymbols.add_i32);
        return fixtureSymbols.add_i64;
      },
    });

    assert.strictEqual(functions.add_i32, fn);
    assert.strictEqual(functions.add_i32(20, 22), 42);
    assert.strictEqual(functions.add_i64(20n, 22n), 42n);
  } finally {
    lib.close();
  }
});

test('getFunctions result is closed with the library after a getter ' +
     'requested the same function', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);
  // Eight integer arguments do not fit any Fast API trampoline, so the closed
  // check is done by the native function rather than the JavaScript guard.
  const signature = { arguments: Array(8).fill('i32'), return: 'i32' };

  const functions = lib.getFunctions({
    sum_8_i32: signature,
    get add_i32() {
      lib.getFunction('sum_8_i32', signature);
      // Release the WeakRef target that V8 keeps alive for the current job,
      // then collect the wrapper of the function cached above so that
      // getFunctions() has to build a new one.
      vm.runInContext('', vm.createContext({}, {
        microtaskMode: 'afterEvaluate',
      }));
      globalThis.gc();
      return fixtureSymbols.add_i32;
    },
  });

  assert.strictEqual(functions.sum_8_i32(1, 2, 3, 4, 5, 6, 7, 8), 36);
  lib.close();
  assert.throws(() => functions.sum_8_i32(1, 2, 3, 4, 5, 6, 7, 8), {
    code: 'ERR_FFI_LIBRARY_CLOSED',
  });
});

test('resolving the same symbol reuses one function', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);
  const definitions = { add_i32: fixtureSymbols.add_i32 };

  try {
    // Every resolution used to build a new callable, allocating another
    // trampoline and making `lib.functions.add_i32` a different function on
    // each read.
    const fn = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    assert.strictEqual(lib.getFunction('add_i32', fixtureSymbols.add_i32), fn);
    assert.strictEqual(lib.functions.add_i32, fn);
    assert.strictEqual(lib.getFunctions().add_i32, fn);
    assert.strictEqual(lib.getFunctions(definitions).add_i32, fn);
    assert.strictEqual(fn(20, 22), 42);
  } finally {
    lib.close();
  }
});

test('a dropped function wrapper is collectable', async () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    // Caching the wrapper must not pin it, so that dropping the last user
    // reference still releases the wrapper and the trampoline it owns.
    let fn = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    const ref = new WeakRef(fn);
    fn = null;

    await gcUntil('a dropped function wrapper is collectable', () => {
      return ref.deref() === undefined;
    });

    fn = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    assert.strictEqual(fn(20, 22), 42);
  } finally {
    lib.close();
  }
});

for (const symbol of [
  'multiply_f64', // Fast API, no JS wrapper
  'add_i32', // Fast API, JS wrapper
  'get_counter', // Fast API, no arguments
  'pointer_to_usize', // Fast API, JS wrapper and Buffer invoker
]) {
  test(`dropping ${symbol} releases the function and its library`, async () => {
    let lib = new ffi.DynamicLibrary(libraryPath);
    let fn = lib.getFunction(symbol, fixtureSymbols[symbol]);
    const fnRef = new WeakRef(fn);
    const libRef = new WeakRef(lib);
    lib = null;
    fn = null;

    await gcUntil(`dropping ${symbol} releases the function and its library`, () => {
      return fnRef.deref() === undefined && libRef.deref() === undefined;
    });
  });
}

test('an optimized Fast API call target can be collected', async () => {
  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    function callMultiply(fn) {
      return fn(20, 22);
    }
    eval('%PrepareFunctionForOptimization(callMultiply)');

    // Collect a function that optimized code has called, then make sure a new
    // function for the same symbol works through a fresh trampoline.
    let fn = lib.getFunction('multiply_f64', fixtureSymbols.multiply_f64);
    assert.strictEqual(callMultiply(fn), 440);
    assert.strictEqual(callMultiply(fn), 440);
    eval('%OptimizeFunctionOnNextCall(callMultiply)');
    assert.strictEqual(callMultiply(fn), 440);

    const ref = new WeakRef(fn);
    fn = null;
    await gcUntil('an optimized Fast API call target can be collected', () => {
      return ref.deref() === undefined;
    });

    fn = lib.getFunction('multiply_f64', fixtureSymbols.multiply_f64);
    assert.strictEqual(callMultiply(fn), 440);
  } finally {
    lib.close();
  }
});

test('FFI functions keep their owning library alive', async () => {
  let lib = new ffi.DynamicLibrary(libraryPath);
  const addI32 = lib.getFunction('add_i32', fixtureSymbols.add_i32);
  const ref = new WeakRef(lib);

  lib = null;

  for (let i = 0; i < 5; i++) {
    await gcUntil(
      'FFI function keeps its owning library alive',
      () => true,
      1,
    );
    assert.ok(ref.deref() instanceof ffi.DynamicLibrary);
    assert.strictEqual(addI32(20, 22), 42);
  }

  ref.deref().close();
  assert.throws(() => addI32(20, 22), /Library is closed/);
});

test('closed libraries reject subsequent operations', () => {
  const { lib, functions } = ffi.dlopen(libraryPath, {
    add_i32: fixtureSymbols.add_i32,
  });

  lib.close();

  assert.throws(() => functions.add_i32(1, 2), /Library is closed/);
  assert.throws(() => lib.getFunction('add_i32', fixtureSymbols.add_i32), /Library is closed/);
  assert.throws(() => lib.getSymbol('add_i32'), /Library is closed/);
  assert.throws(() => lib.getFunctions({ add_i32: fixtureSymbols.add_i32 }), /Library is closed/);
  assert.throws(() => lib.getSymbols(), /Library is closed/);
});

test('closing the library from a signature getter of a cached function', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);
  lib.getFunction('add_i32', fixtureSymbols.add_i32);

  assert.throws(() => {
    lib.getFunction('add_i32', {
      arguments: ['i32', 'i32'],
      get return() {
        lib.close();
        return 'i32';
      },
    });
  }, { code: 'ERR_FFI_LIBRARY_CLOSED' });
});

test('optimized fast calls reject calls after the library is closed', () => {
  const { lib, functions } = ffi.dlopen(libraryPath, {
    multiply_f64: fixtureSymbols.multiply_f64,
  });

  function hot(a, b) {
    return functions.multiply_f64(a, b);
  }

  eval('%PrepareFunctionForOptimization(hot)');
  assert.strictEqual(hot(2, 3), 6);
  eval('%OptimizeFunctionOnNextCall(hot)');
  assert.strictEqual(hot(2, 3), 6);

  lib.close();
  assert.throws(() => hot(2, 3), {
    code: 'ERR_FFI_LIBRARY_CLOSED',
    message: 'Library is closed',
  });
});

test('DynamicLibrary supports Symbol.dispose', () => {
  const lib = new ffi.DynamicLibrary(libraryPath);
  const addI32 = lib.getFunction('add_i32', fixtureSymbols.add_i32);

  assert.strictEqual(typeof lib[Symbol.dispose], 'function');
  assert.strictEqual(addI32(20, 22), 42);

  lib[Symbol.dispose]();

  assert.throws(() => addI32(1, 2), /Library is closed/);
  assert.throws(() => lib.getSymbol('add_i32'), /Library is closed/);

  // Disposing twice is a no-op.
  lib[Symbol.dispose]();
  lib.close();
});

test('using declaration closes DynamicLibrary on scope exit', () => {
  let captured;
  {
    using lib = new ffi.DynamicLibrary(libraryPath);
    captured = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    assert.strictEqual(captured(20, 22), 42);
  }

  assert.throws(() => captured(1, 2), /Library is closed/);
});

test('dlopen return value is disposable', () => {
  let capturedLib;
  let capturedFn;
  {
    using handle = ffi.dlopen(libraryPath, {
      add_i32: fixtureSymbols.add_i32,
    });
    assert.strictEqual(typeof handle[Symbol.dispose], 'function');
    capturedLib = handle.lib;
    capturedFn = handle.functions.add_i32;
    assert.strictEqual(capturedFn(20, 22), 42);
  }

  assert.throws(() => capturedFn(1, 2), /Library is closed/);
  assert.throws(() => capturedLib.getSymbol('add_i32'), /Library is closed/);
});

test('using still disposes DynamicLibrary when block throws', () => {
  const sentinel = new Error('boom');
  let captured;

  assert.throws(() => {
    using lib = new ffi.DynamicLibrary(libraryPath);
    captured = lib.getFunction('add_i32', fixtureSymbols.add_i32);
    assert.strictEqual(captured(20, 22), 42);
    throw sentinel;
  }, sentinel);

  assert.throws(() => captured(1, 2), /Library is closed/);
});

test('dynamic library APIs validate failures and bad signatures', () => {
  assert.throws(() => {
    ffi.dlopen('missing-library-for-ffi-tests.so');
  }, /dlopen failed:/);

  assert.throws(() => {
    ffi.dlopen(`${libraryPath}\0suffix`);
  }, /Library path must not contain null bytes/);

  assert.throws(() => {
    ffi.dlopen(libraryPath, {
      add_i32: fixtureSymbols.add_i32,
      missing_symbol: { return: 'void', arguments: [] },
    });
  }, /dlsym failed:/);

  {
    const { lib, functions } = ffi.dlopen(libraryPath, {
      add_i32: fixtureSymbols.add_i32,
    });
    try {
      assert.strictEqual(functions.add_i32(20, 22), 42);
    } finally {
      lib.close();
    }
  }

  const lib = new ffi.DynamicLibrary(libraryPath);

  try {
    assert.throws(() => {
      lib.getFunction('missing_symbol', { return: 'void', arguments: [] });
    }, /dlsym failed:/);

    assert.throws(() => {
      lib.getFunction('add_i32\0suffix', fixtureSymbols.add_i32);
    }, /Function name must not contain null bytes/);

    assert.throws(() => {
      lib.getSymbol('add_i32\0suffix');
    }, /Symbol name must not contain null bytes/);

    assert.throws(() => {
      lib.getFunctions({
        add_i32: fixtureSymbols.add_i32,
        missing_symbol: { return: 'void', arguments: [] },
      });
    }, /dlsym failed:/);

    assert.strictEqual(lib.getFunction('add_i32', {
      return: 'pointer',
      arguments: ['pointer'],
    }).pointer, lib.getSymbol('add_i32'));

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 'i32\0bad', arguments: [] });
    }, /Return value type of function add_i32 must not contain null bytes/);

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 'i32', arguments: ['i32\0bad'] });
    }, /Argument 0 of function add_i32 must not contain null bytes/);

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 1, arguments: [] });
    }, {
      code: 'ERR_INVALID_ARG_TYPE',
    });

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 'i32', arguments: 'i32' });
    }, {
      code: 'ERR_INVALID_ARG_TYPE',
    });

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 'i32', arguments: [1] });
    }, {
      code: 'ERR_INVALID_ARG_TYPE',
    });

    assert.throws(() => {
      lib.getFunctions('not an object');
    }, {
      name: 'TypeError',
      message: 'Functions signatures must be an object',
    });

    assert.throws(() => {
      lib.getFunctions([]);
    }, {
      name: 'TypeError',
      message: 'Functions signatures must be an object',
    });

    assert.throws(() => {
      lib.getFunctions([fixtureSymbols.add_i32]);
    }, {
      name: 'TypeError',
      message: 'Functions signatures must be an object',
    });

    assert.throws(() => {
      lib.getFunctions({ add_i32: 1 });
    }, {
      name: 'TypeError',
      message: 'Signature of function add_i32 must be an object',
    });

    assert.throws(() => {
      lib.getFunction('add_i32', { return: 'bogus', arguments: [] });
    }, /Unsupported FFI type: bogus/);

    const hasTrapError = new Error('signature has trap');
    assert.throws(() => {
      lib.getFunction('add_i32', new Proxy({}, {
        has(target, key) {
          if (key === 'return') {
            throw hasTrapError;
          }
          return Reflect.has(target, key);
        },
      }));
    }, hasTrapError);

    const getterError = new Error('signature getter');
    assert.throws(() => {
      lib.getFunction('add_i32', {
        return: 'i32',
        get arguments() {
          throw getterError;
        },
      });
    }, getterError);
  } finally {
    lib.close();
  }
});
