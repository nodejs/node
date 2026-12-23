'use strict';
// Synchronous convenience methods called with only maxOutputLength and, for
// zstd, params skip the stream. Check that they behave exactly like calls that
// go through it, which passing the default chunkSize forces.

require('../common');
const assert = require('assert');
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
  assert.deepStrictEqual(actual, run({ ...opts, chunkSize }));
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
{
  const compressed = zlib.zstdCompressSync(inputs[4], { params: { [ZSTD_c_windowLog]: 15 } });
  assert.strictEqual(
    check('zstdDecompressSync', compressed, { params: { [ZSTD_d_windowLogMax]: 10 } }).code,
    'ZSTD_error_frameParameter_windowTooLarge');
  assert.deepStrictEqual(
    check('zstdDecompressSync', compressed, { params: { [ZSTD_d_windowLogMax]: 15 } }).result,
    inputs[4]);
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
