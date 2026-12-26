'use strict';
// Synchronous convenience methods called with only maxOutputLength and, for
// zstd, params skip the stream. Check that they behave exactly like calls that
// go through it, which passing the default chunkSize forces.

require('../common');
const assert = require('assert');
const { createHook } = require('async_hooks');
const fs = require('fs');
const zlib = require('zlib');

const {
  Z_DEFAULT_CHUNK: chunkSize,
  ZSTD_c_checksumFlag,
  ZSTD_c_compressionLevel,
  ZSTD_c_windowLog,
  ZSTD_d_windowLogMax,
} = zlib.constants;

const text = fs.readFileSync(__filename);
const inputs = [
  Buffer.alloc(0),
  Buffer.from('hello'),
  text,
  Buffer.alloc(chunkSize, 'a'),
  Buffer.alloc(3 * chunkSize + 1, text),
];

function check(method, input, opts) {
  const run = (opts) => {
    try {
      return { result: zlib[method](input, opts) };
    } catch (err) {
      return { name: err.name, code: err.code, errno: err.errno, message: err.message };
    }
  };
  const actual = run(opts);
  const expected = run({ ...opts, chunkSize });
  // Don't let assert print the difference between large buffers.
  assert.deepStrictEqual({ ...actual, result: actual.result?.length },
                         { ...expected, result: expected.result?.length });
  assert.ok(actual.result === undefined || actual.result.equals(expected.result));
  return actual;
}

for (const [compress, decompress] of [
  ['deflateSync', 'inflateSync'],
  ['gzipSync', 'gunzipSync'],
  ['gzipSync', 'unzipSync'],
  ['deflateRawSync', 'inflateRawSync'],
  ['brotliCompressSync', 'brotliDecompressSync'],
  ['zstdCompressSync', 'zstdDecompressSync'],
]) {
  for (const input of inputs) {
    const compressed = zlib[compress](input);
    const size = Math.max(input.length, 1);

    assert.deepStrictEqual(
      check(compress, input, { maxOutputLength: compressed.length }).result, compressed);
    assert.deepStrictEqual(
      check(decompress, compressed, { maxOutputLength: size }).result, input);

    if (input.length > 1) {
      assert.strictEqual(
        check(compress, input, { maxOutputLength: compressed.length - 1 }).code,
        'ERR_BUFFER_TOO_LARGE');
      assert.strictEqual(
        check(decompress, compressed, { maxOutputLength: size - 1 }).code,
        'ERR_BUFFER_TOO_LARGE');
      // The limit only applies to that call.
      assert.deepStrictEqual(zlib[decompress](compressed), input);
    }
  }

  check(decompress, Buffer.from('not compressed'), { maxOutputLength: 100 });
  check(decompress, zlib[compress](text).subarray(0, 100), { maxOutputLength: 1e6 });

  for (const maxOutputLength of [0, -1, 1.5, Infinity, NaN, null, '10', {}])
    check(compress, text, { maxOutputLength });
  // Options are validated before the input.
  check(compress, 42, { maxOutputLength: 0 });
  check(compress, 42, { maxOutputLength: 10 });
}

// Zstd parameters.
for (const params of [
  { [ZSTD_c_compressionLevel]: 1 },
  { [ZSTD_c_compressionLevel]: 9, [ZSTD_c_checksumFlag]: true },
  { [ZSTD_c_windowLog]: 10 },
  { [ZSTD_c_windowLog]: 1000 },
  { [ZSTD_c_compressionLevel]: '1' },
  { 'invalid': 1 },
  { '-1': 1 },
  {},
  null,
]) {
  check('zstdCompressSync', text, { params });
  check('zstdCompressSync', text, { params, maxOutputLength: 1e6 });
  // The parameters only apply to that call.
  check('zstdCompressSync', text, { maxOutputLength: 1e6 });
}
// They are validated before the other option and the input.
check('zstdCompressSync', 42, { params: { 'invalid': 1 } });
check('zstdCompressSync', text, { params: { 'invalid': 1 }, maxOutputLength: 0 });
{
  // A call from an async hook doesn't change the parameters of the outer one.
  const expected = zlib.zstdCompressSync(text, { chunkSize });
  // Too large for the handle to be reused, so every call creates one.
  const large = Buffer.alloc(1024 * 1024, text);
  const expectedLarge = zlib.zstdCompressSync(large, { chunkSize });
  const params = { [ZSTD_c_checksumFlag]: true };
  const expectedWithParams = zlib.zstdCompressSync(text, { params, chunkSize });
  let nested = false;
  const hook = createHook({
    init(id, type) {
      if (type === 'ZLIB' && !nested) {
        nested = true;
        // Passing chunkSize creates a stream, which uses the shared parameters.
        const params = { [ZSTD_c_checksumFlag]: true, [ZSTD_c_windowLog]: 10 };
        zlib.zstdCompressSync(text, { params, chunkSize });
        zlib.zstdCompressSync(text, { params });
        nested = false;
      }
    },
  }).enable();
  // Not deepStrictEqual(), which is slow to print the difference.
  assert.ok(zlib.zstdCompressSync(large).equals(expectedLarge));
  assert.deepStrictEqual(zlib.zstdCompressSync(text, { params }), expectedWithParams);
  assert.deepStrictEqual(zlib.zstdCompressSync(text), expected);
  hook.disable();
  assert.deepStrictEqual(zlib.zstdCompressSync(text), expected);
}
{
  const compressed = zlib.zstdCompressSync(inputs[4], { params: { [ZSTD_c_windowLog]: 15 } });
  assert.strictEqual(
    check('zstdDecompressSync', compressed, { params: { [ZSTD_d_windowLogMax]: 10 } }).code,
    'ZSTD_error_frameParameter_windowTooLarge');
  assert.deepStrictEqual(
    check('zstdDecompressSync', compressed, { params: { [ZSTD_d_windowLogMax]: 15 } }).result,
    inputs[4]);
}

// The window size in the header is respected, and it's not kept for later calls.
for (const [compress, decompress] of [
  ['deflateSync', 'inflateSync'],
  ['deflateSync', 'unzipSync'],
]) {
  // The distance between repetitions is larger than the smallest window.
  const input = Buffer.alloc(4 * chunkSize);
  for (let i = 0; i < 4096; i++)
    input[i] = (i * i * 31 + i * 7) >>> 3;
  for (let i = 4096; i < input.length; i++)
    input[i] = input[i - 4096];
  const compressed = zlib[compress](input);
  const invalid = Buffer.from(compressed);
  invalid[0] = 0x08;
  invalid[1] = 31 - ((invalid[0] << 8) % 31);
  const small = zlib[compress](text, { windowBits: 9 });

  assert.deepStrictEqual(check(decompress, small, { maxOutputLength: 1e6 }).result, text);
  assert.strictEqual(check(decompress, invalid, { maxOutputLength: 1e6 }).code, 'Z_DATA_ERROR');
  assert.deepStrictEqual(check(decompress, compressed, { maxOutputLength: 1e6 }).result, input);

  // The header is also read correctly from other kinds of views.
  for (const View of [DataView, Uint16Array, Float64Array, BigInt64Array]) {
    const view = (data) => {
      const bytes = new Uint8Array(Math.ceil(data.length / 8) * 8 + 8);
      bytes.set(data, 8);
      return new View(bytes.buffer, 8);
    };
    assert.deepStrictEqual(
      check(decompress, view(compressed), { maxOutputLength: 1e6 }).result, input);
    assert.strictEqual(
      check(decompress, view(invalid), { maxOutputLength: 1e6 }).code, 'Z_DATA_ERROR');
  }
}

// Any other option is still honored, wherever it's defined.
{
  const input = Buffer.from('hello '.repeat(100));
  const dictionary = Buffer.from('hello hello hello');
  const compressed = zlib.deflateSync(input, { dictionary });
  const { buffer, engine } = zlib.inflateSync(
    compressed, { maxOutputLength: 1000, dictionary, info: true });
  assert.deepStrictEqual(buffer, input);
  assert.ok(engine instanceof zlib.Inflate);

  class Options {
    maxOutputLength = 1000;
    get dictionary() { return dictionary; }
  }
  assert.deepStrictEqual(zlib.inflateSync(compressed, new Options()), input);
  assert.throws(() => zlib.inflateSync(compressed, { maxOutputLength: 1000 }), {
    code: 'Z_NEED_DICT',
  });
  assert.throws(() => zlib.deflateSync(input, { maxOutputLength: 1000, level: 100 }), {
    code: 'ERR_OUT_OF_RANGE',
  });
  // Params are ignored by the zlib engines, as before.
  assert.deepStrictEqual(
    zlib.deflateSync(input, { maxOutputLength: 1000, params: { foo: 1 } }),
    zlib.deflateSync(input));
}
