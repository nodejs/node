'use strict';

const common = require('../common');
const assert = require('assert');
const { Buffer, rapidHash, sipHash13, sipHash24 } = require('buffer');

const sipHashes = [sipHash13, sipHash24];
const zeroKey = Buffer.alloc(16);
const key = Buffer.from(Array.from({ length: 16 }, (_, i) => i));
const seed = 0x0123456789abcdefn;

// Reference values generated with the upstream C implementations:
// rapidhash() and rapidhash_withSeed() from https://github.com/Nicoshev/rapidhash,
// and https://github.com/veorq/SipHash with cROUNDS=1 and dROUNDS=3. The values
// for sipHash24() were generated with OpenSSL.
// The lengths cover each branch of rapidhash and both sides of its boundaries.
const message = Buffer.from(
  Array.from({ length: 1024 }, (_, i) => (i * 7 + (i >> 8)) & 0xff));
[
  // [length, rapidHash(input), rapidHash(input, seed), sipHash13(input, key),
  //  sipHash24(input, key)]
  [0, 0x0338dc4be2cecdaen, 0x565ef32cd8efb3ddn, 0xabac0158050fc4dcn,
   0x726fdb47dd0e0e31n],
  [1, 0x4f23c791b16eba02n, 0x21b86e20524c02f2n, 0xc9f49bf37d57ca93n,
   0x74f839c593dc67fdn],
  [3, 0x4ec0af6d54214ee1n, 0xc42d9f9506a7a447n, 0xa8386043b7241336n,
   0xbac781b6610add0bn],
  [4, 0xeb181524828a8b70n, 0xaa11654ca48e0ff6n, 0xd54e4917c00075ben,
   0x10646f7bd1e6bfaen],
  [7, 0x1a2afa0763152588n, 0xa8d7ebb781665bb8n, 0xe67d620a07fe7008n,
   0x0c72fff2256fc020n],
  [8, 0xe57defd725c43996n, 0xa9b9dae307b07122n, 0xa1a1f29da3a8c5b7n,
   0x5ebc0d8fca2c614fn],
  [16, 0x6f26c57ac61b5489n, 0x7405c442c78553dbn, 0x7b7060496ff812c3n,
   0x50660861f76ea59cn],
  [17, 0x5116a1585bb367b1n, 0xf1e088dc8d048a44n, 0x29cadd3f49116e46n,
   0x8266269476ef1636n],
  [32, 0xb1a37a83ff27e9e0n, 0xf752374dcae7d968n, 0xbebae004dc2eef59n,
   0x06c1485606ed8419n],
  [33, 0xbb6a6a28d4bce786n, 0xd93392f3a1607b37n, 0x11c2aef738e806fdn,
   0xb01101e8151d5476n],
  [48, 0xa7bba27db473ac77n, 0xa8f0ab760622fe58n, 0xa81add2b3aa710a3n,
   0xe87c8f7b44ebfc7cn],
  [49, 0xed8dce532d203b32n, 0xcee0ea7702534746n, 0x794c5214b2a67e6en,
   0x7e904e0740bdbd19n],
  [64, 0x70441ff0f0d14f25n, 0x6570717e95b321e3n, 0xe4f6ca9b35993befn,
   0xc7b60c5195018cb9n],
  [65, 0x8ec99e6c1d5f1870n, 0x033db230d4c6d205n, 0x54c0497e87241f11n,
   0x233e52fff1f2579cn],
  [80, 0x994b20c06d95fff8n, 0x6d51d024102edc66n, 0x50fb7e7727a561e6n,
   0xcf50cfa94a9cfc65n],
  [81, 0x7c984dbb07f244a2n, 0x7a9c6c8507210ca3n, 0xc7d25ec7f1352194n,
   0x24daf940220b8e7en],
  [96, 0x3313b222c4659031n, 0xe1b1bb1e0989363an, 0x9387d17f0c5c37d2n,
   0x3db92f3039c42b17n],
  [97, 0x01d509f942a9b943n, 0xffa45c813134a0ddn, 0x37173c7bddce5526n,
   0x660353297934b986n],
  [112, 0x9a93fce31274c285n, 0x7174162e370e8707n, 0xf16e929428954687n,
   0xe7bac16ed9eb092dn],
  [113, 0xbf3af112150af390n, 0xf8b7018d44fc1b78n, 0x20e2850d6af724d6n,
   0x4fe88c025f88e563n],
  [224, 0x3cf0acc666ef5cc0n, 0x144e18300ef6ae37n, 0x64904bf97d74e6c0n,
   0x9ee4360e217eaff3n],
  [225, 0xd710bb34fa045079n, 0x1b6dbf18fae8936an, 0x5569c8f23191e177n,
   0xd869e37a3c559127n],
  [1024, 0xdbb344903e9f2912n, 0x3a8f40d4138c6b67n, 0xdd7708c872fcbfc4n,
   0x714d5865d77b0ce3n],
].forEach(([length, unseeded, seeded, sip13, sip24]) => {
  const input = message.subarray(0, length);
  assert.strictEqual(rapidHash(input), unseeded);
  assert.strictEqual(rapidHash(input, undefined), unseeded);
  assert.strictEqual(rapidHash(input, 0n), unseeded);
  assert.strictEqual(rapidHash(input, seed), seeded);
  assert.strictEqual(sipHash13(input, key), sip13);
  assert.strictEqual(sipHash24(input, key), sip24);

  // The alignment of the input must not matter.
  const unaligned = new Uint8Array(length + 1).subarray(1);
  unaligned.set(input);
  assert.strictEqual(rapidHash(unaligned, seed), seeded);
  assert.strictEqual(sipHash13(unaligned, key), sip13);
  assert.strictEqual(sipHash24(unaligned, key), sip24);
});

// Every bit of the seed is significant, up to the maximum value.
{
  const hashes = new Set([rapidHash('a')]);
  for (let i = 0n; i < 64n; i++) hashes.add(rapidHash('a', 1n << i));
  hashes.add(rapidHash('a', 2n ** 64n - 1n));
  assert.strictEqual(hashes.size, 66);
}

// Every byte of the key is significant.
for (const sipHash of sipHashes) {
  const hashes = new Set([sipHash('a', zeroKey)]);
  for (let i = 0; i < 16; i++) {
    const k = Buffer.alloc(16);
    k[i] = 1;
    hashes.add(sipHash('a', k));
  }
  assert.strictEqual(hashes.size, 17);
}

function assertSameHash(a, b) {
  assert.strictEqual(rapidHash(a, seed), rapidHash(b, seed));
  for (const sipHash of sipHashes) {
    assert.strictEqual(sipHash(a, key), sipHash(b, key));
  }
}

// The UTF-8 encoding of a string, with lone surrogates encoded as WTF-8.
function toWtf8(string) {
  return Buffer.concat(Array.from(string, (char) => {
    if (char.isWellFormed()) return Buffer.from(char);
    const code = char.charCodeAt(0);
    return Buffer.from([0xed, 0x80 | ((code >> 6) & 0x3f), 0x80 | (code & 0x3f)]);
  }));
}

// Strings are hashed as UTF-8, whatever their internal representation.
{
  let cons = '';
  for (let i = 0; i < 1000; i++) cons += `x${i}\u00e9`;
  for (const string of [
    '',
    'hello',
    'nul\0nul',
    'caf\u00e9',
    '\u20ac',
    '\u{1f600}',
    '\u0100two-byte with a latin1 slice'.slice(1),
    'a'.repeat(5000),
    '\u00e9'.repeat(5000),
    '\u20ac'.repeat(5000),
    cons,
    cons + '\u20ac',
  ]) {
    assertSameHash(string, Buffer.from(string));
  }
}

// Strings around the size at which the UTF-8 buffer moves to the heap. Each one
// is built by concatenation, so that it has to be flattened.
for (const length of [
  340, 341, 342, 511, 512, 513, 1022, 1023, 1024, 1025, 2048,
]) {
  for (const last of ['a', '\u00e9', '\u20ac', '\ud800']) {
    for (const unit of ['a', '\u00e9', '\u20ac']) {
      const string = unit.repeat(length - 1) + last;
      assertSameHash(string, toWtf8(string));
    }
  }
}

// Lone surrogates are encoded as WTF-8, but surrogate pairs as UTF-8.
assertSameHash('\ud800', Buffer.from('eda080', 'hex'));
assertSameHash('\udfff', Buffer.from('edbfbf', 'hex'));
assertSameHash('a\ud800b\udc00', Buffer.from('61eda08062edb080', 'hex'));
assertSameHash('\ude00\ud83d', Buffer.from('edb880eda0bd', 'hex'));
assertSameHash('\ud83d\ud83d\ude00', Buffer.from('eda0bdf09f9880', 'hex'));

// Strings that only differ in their lone surrogates have different hashes.
{
  const strings = ['\ufffd'];
  for (let i = 0xd800; i <= 0xdfff; i++) strings.push(String.fromCharCode(i));
  for (const hash of [
    (string) => rapidHash(string, seed),
    (string) => sipHash13(string, key),
    (string) => sipHash24(string, key),
  ]) {
    assert.strictEqual(new Set(strings.map(hash)).size, strings.length);
  }
}

// All supported input types hash the bytes that they refer to.
{
  const { buffer } = new Uint8Array(message.subarray(0, 128));
  const shared = new SharedArrayBuffer(128);
  new Uint8Array(shared).set(new Uint8Array(buffer));
  assertSameHash(buffer, message.subarray(0, 128));
  assertSameHash(shared, message.subarray(0, 128));
  assertSameHash(new Uint8Array(shared), message.subarray(0, 128));
  for (const view of common.getArrayBufferViews(Buffer.from(buffer))) {
    if (view instanceof DataView) continue;
    assertSameHash(view, message.subarray(0, 128));
  }
  assertSameHash(new Uint16Array(buffer, 8, 4), message.subarray(8, 16));
}

// All supported key types are equivalent.
{
  const { buffer } = new Uint8Array(key);
  const shared = new SharedArrayBuffer(16);
  new Uint8Array(shared).set(key);
  for (const sipHash of sipHashes) {
    const expected = sipHash('hello', key);
    for (const k of [
      buffer, shared, new Uint8Array(buffer), new BigUint64Array(buffer),
    ]) {
      assert.strictEqual(sipHash('hello', k), expected);
    }
  }
}

// Detached inputs are treated as empty, and detached keys are rejected.
{
  const buffer = new ArrayBuffer(16);
  const view = new Uint8Array(buffer);
  structuredClone(buffer, { transfer: [buffer] });
  for (const detached of [buffer, view]) {
    assertSameHash(detached, '');
    for (const sipHash of sipHashes) {
      assert.throws(() => sipHash('', detached), { code: 'ERR_INVALID_ARG_VALUE' });
    }
  }
}

// Invalid arguments.
for (const input of [
  undefined, null, 1, 1n, true, {}, [], Symbol('a'), () => {},
  new String('a'), new DataView(new ArrayBuffer(16)),
]) {
  const expected = { code: 'ERR_INVALID_ARG_TYPE', message: /"input"/ };
  assert.throws(() => rapidHash(input), expected);
  assert.throws(() => sipHash13(input, key), expected);
  assert.throws(() => sipHash24(input, key), expected);
}

for (const invalid of [null, 0, 1, '1', true, {}, Symbol('a')]) {
  assert.throws(() => rapidHash('', invalid), {
    code: 'ERR_INVALID_ARG_TYPE',
    message: /"seed"/,
  });
}
for (const invalid of [-1n, 2n ** 64n, 2n ** 128n]) {
  assert.throws(() => rapidHash('', invalid), { code: 'ERR_OUT_OF_RANGE' });
}

for (const invalid of [
  undefined, null, 1, 1n, 'a'.repeat(16), {}, Array(16).fill(0),
]) {
  for (const sipHash of sipHashes) {
    assert.throws(() => sipHash('', invalid), {
      code: 'ERR_INVALID_ARG_TYPE',
      message: /"key"/,
    });
  }
}
for (const length of [0, 8, 15, 17, 32]) {
  for (const sipHash of sipHashes) {
    assert.throws(() => sipHash('', Buffer.alloc(length)), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  }
}
