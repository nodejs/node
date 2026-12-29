// Flags: --expose-internals

// This tests Node.js-specific behaviors of TextDecoder

'use strict';

const common = require('../common');

const assert = require('assert');
const { customInspectSymbol: inspect } = require('internal/util');
const util = require('util');

const buf = Buffer.from([0xef, 0xbb, 0xbf, 0x74, 0x65,
                         0x73, 0x74, 0xe2, 0x82, 0xac]);

const encoding_sets = ['unicode-1-1-utf-8', 'unicode11utf8', 'unicode20utf8',
                       'utf8', 'utf-8', 'x-unicode20utf8'];
// Make Sure TextDecoder exist
assert(TextDecoder);

// Test TextDecoder, UTF-8, fatal: false, ignoreBOM: false
{
  encoding_sets.forEach((i) => {
    const dec = new TextDecoder(i);
    assert.strictEqual(dec.encoding, 'utf-8');
    const res = dec.decode(buf);
    assert.strictEqual(res, 'test€');
  });

  encoding_sets.forEach((i) => {
    const dec = new TextDecoder(i);
    let res = '';
    res += dec.decode(buf.slice(0, 8), { stream: true });
    res += dec.decode(buf.slice(8));
    assert.strictEqual(res, 'test€');
  });
}

// Test TextDecoder, UTF-8, fatal: false, ignoreBOM: true
{
  encoding_sets.forEach((i) => {
    const dec = new TextDecoder(i, { ignoreBOM: true });
    const res = dec.decode(buf);
    assert.strictEqual(res, '\ufefftest€');
  });

  encoding_sets.forEach((i) => {
    const dec = new TextDecoder(i, { ignoreBOM: true });
    let res = '';
    res += dec.decode(buf.slice(0, 8), { stream: true });
    res += dec.decode(buf.slice(8));
    assert.strictEqual(res, '\ufefftest€');
  });
}

// Invalid encoders
{
  ['meow', 'nonunicode', 'foo', 'bar'].forEach((fakeEncoding) => {
    assert.throws(
      () => { new TextDecoder(fakeEncoding); },
      {
        code: 'ERR_ENCODING_NOT_SUPPORTED',
        name: 'RangeError'
      }
    );
  });
}

// Test TextDecoder, UTF-8, fatal: true, ignoreBOM: false
['unicode-1-1-utf-8', 'utf8', 'utf-8'].forEach((i) => {
  const dec = new TextDecoder(i, { fatal: true });
  assert.throws(() => dec.decode(buf.slice(0, 8)),
                {
                  code: 'ERR_ENCODING_INVALID_ENCODED_DATA',
                  name: 'TypeError',
                  message: 'The encoded data was not valid ' +
                        'for encoding utf-8'
                });
});

['unicode-1-1-utf-8', 'utf8', 'utf-8'].forEach((i) => {
  const dec = new TextDecoder(i, { fatal: true });
  dec.decode(buf.slice(0, 8), { stream: true });
  dec.decode(buf.slice(8));
});

// Test TextDecoder, label undefined, options null
{
  const dec = new TextDecoder(undefined, null);
  assert.strictEqual(dec.encoding, 'utf-8');
  assert.strictEqual(dec.fatal, false);
  assert.strictEqual(dec.ignoreBOM, false);
  assert.strictEqual(dec[Symbol.toStringTag], 'TextDecoder');
}

// Test TextDecoder, UTF-16le
{
  const dec = new TextDecoder('utf-16le');
  const res = dec.decode(Buffer.from('test€', 'utf-16le'));
  assert.strictEqual(res, 'test€');
}

// Test TextDecoder, UTF-16be
if (common.hasIntl) {
  const dec = new TextDecoder('utf-16be');
  const res = dec.decode(Buffer.from('test€', 'utf-16le').swap16());
  assert.strictEqual(res, 'test€');
}

// Test TextDecoder inspect with hidden fields
{
  const dec = new TextDecoder('utf-8', { ignoreBOM: true });
  assert.strictEqual(
    util.inspect(dec, { showHidden: true }),
    'TextDecoder {\n' +
    '  encoding: \'utf-8\',\n' +
    '  fatal: false,\n' +
    '  ignoreBOM: true,\n' +
    '  Symbol(flags): 4,\n' +
    '  Symbol(handle): undefined\n' +
    '}'
  );
}


// Test TextDecoder inspect without hidden fields
{
  const dec = new TextDecoder('utf-8', { ignoreBOM: true });
  assert.strictEqual(
    util.inspect(dec, { showHidden: false }),
    'TextDecoder { encoding: \'utf-8\', fatal: false, ignoreBOM: true }'
  );
}

// Test TextDecoder inspect with negative depth
{
  const dec = new TextDecoder();
  assert.strictEqual(util.inspect(dec, { depth: -1 }), '[TextDecoder]');
}

{
  const inspectFn = TextDecoder.prototype[inspect];
  const decodeFn = TextDecoder.prototype.decode;
  const {
    encoding: { get: encodingGetter },
    fatal: { get: fatalGetter },
    ignoreBOM: { get: ignoreBOMGetter },
  } = Object.getOwnPropertyDescriptors(TextDecoder.prototype);

  const instance = new TextDecoder();

  const expectedError = {
    code: 'ERR_INVALID_THIS',
    name: 'TypeError',
    message: 'Value of "this" must be of type TextDecoder'
  };

  inspectFn.call(instance, Infinity, {});
  decodeFn.call(instance);
  encodingGetter.call(instance);
  fatalGetter.call(instance);
  ignoreBOMGetter.call(instance);

  const invalidThisArgs = [{}, [], true, 1, '', new TextEncoder()];
  invalidThisArgs.forEach((i) => {
    assert.throws(() => inspectFn.call(i, Infinity, {}), expectedError);
    assert.throws(() => decodeFn.call(i), expectedError);
    assert.throws(() => encodingGetter.call(i), expectedError);
    assert.throws(() => fatalGetter.call(i), expectedError);
    assert.throws(() => ignoreBOMGetter.call(i), expectedError);
  });
}

{
  assert.throws(
    () => new TextDecoder('utf-8', 1),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    }
  );
}

// Test TextDecoder for incomplete UTF-8 byte sequence.
{
  const decoder = new TextDecoder();
  const chunk = new Uint8Array([0x66, 0x6f, 0x6f, 0xed]);
  const str = decoder.decode(chunk);
  assert.strictEqual(str, 'foo\ufffd');
}

if (common.hasIntl) {
  try {
    const decoder = new TextDecoder('Shift_JIS');
    const chunk = new Uint8Array([-1]);
    const str = decoder.decode(chunk);
    assert.strictEqual(str, '\ufffd');
  } catch (e) {
    // Encoding may not be available, e.g. small-icu builds
    assert.strictEqual(e.code, 'ERR_ENCODING_NOT_SUPPORTED');
  }
}

{
  const buffer = new ArrayBuffer(1);
  const view = new Uint8Array(buffer);
  new MessageChannel().port1.postMessage(buffer, [buffer]); // buffer is detached
  const decoder = new TextDecoder();
  assert.strictEqual(decoder.decode(buffer), '');
  assert.strictEqual(decoder.decode(view), '');
}

// Test TextDecoder with on-heap Uint8Arrays (<= 64 bytes), BOM-only inputs,
// and streaming BOM preservation after a split multi-byte sequence.
{
  const decoder = new TextDecoder();
  assert.strictEqual(decoder.decode(new Uint8Array(0)), '');
  assert.strictEqual(decoder.decode(new Uint8Array([0xef, 0xbb, 0xbf])), '');
  assert.strictEqual(
    decoder.decode(new Uint8Array([0x68, 0x65, 0x6c, 0x6c, 0x6f])),
    'hello',
  );
  const onHeap64 = new Uint8Array(64);
  onHeap64.fill(0x61);
  assert.strictEqual(decoder.decode(onHeap64), 'a'.repeat(64));

  // Streaming: a BOM immediately after a split multi-byte sequence is not at
  // the start of the stream and must be preserved as U+FEFF.
  const streamDec = new TextDecoder();
  assert.strictEqual(
    streamDec.decode(new Uint8Array([0xe2, 0x82]), { stream: true }),
    '',
  );
  assert.strictEqual(
    streamDec.decode(new Uint8Array([0xac, 0xef, 0xbb, 0xbf, 0x61])),
    '€\ufeffa',
  );
}

// Test fatal UTF-8 decoding on invalid inputs across short, Latin1-range,
// and multi-byte stack/heap buffer sizes.
{
  const fatalDec = new TextDecoder('utf-8', { fatal: true });
  const expectedError = {
    code: 'ERR_ENCODING_INVALID_ENCODED_DATA',
    name: 'TypeError',
  };

  // All bytes < 0xC4 (triggers Latin1 prescan) with invalid UTF-8 sequence.
  const invalidLatin1 = new Uint8Array(512).fill(0x61);
  invalidLatin1[300] = 0xc2;
  invalidLatin1[301] = 0x20;
  assert.throws(() => fatalDec.decode(invalidLatin1), expectedError);

  // Non-Latin1 invalid UTF-8 across short, single-pass stack, and heap sizes.
  for (const size of [16, 64, 512, 8192]) {
    const invalidUtf8 = new Uint8Array(size).fill(0x61);
    invalidUtf8[0] = 0xe2;
    invalidUtf8[1] = 0x82;
    invalidUtf8[2] = 0xac;
    invalidUtf8[size - 2] = 0xed;
    invalidUtf8[size - 1] = 0xa0;
    assert.throws(() => fatalDec.decode(invalidUtf8), expectedError);
  }
}
