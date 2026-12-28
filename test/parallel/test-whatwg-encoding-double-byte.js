'use strict';

const common = require('../common');
if (!common.hasFullICU) common.skip('missing full ICU');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const { createHash } = require('crypto');

// Refs: https://encoding.spec.whatwg.org/#legacy-multi-byte-korean-encodings
// Refs: https://encoding.spec.whatwg.org/#legacy-multi-byte-japanese-encodings

const bytes = (...values) => Uint8Array.from(values);
const invalid = { code: 'ERR_ENCODING_INVALID_ENCODED_DATA' };

// Every pair, compared with index-euc-kr.txt and index-jis0208.txt of the
// standard. The hashes are of one 'pair code' line for each valid pair.
for (const { encoding, isLead, count, sha256 } of [
  {
    encoding: 'euc-kr',
    isLead: (byte) => byte >= 0x81 && byte <= 0xfe,
    count: 17048,
    sha256: '005b03f18598a8f5f6f54ebfea3cfedb7d7fc5ee0c054f6411fef268dca6d10a',
  },
  {
    encoding: 'shift_jis',
    isLead: (byte) => (byte >= 0x81 && byte <= 0x9f) || (byte >= 0xe0 && byte <= 0xfc),
    count: 9604,
    sha256: '54ec97d7d3b64658bd012cf612f3868f71057bf1770b7f92c21a44aa537712c0',
  },
]) {
  const loose = new TextDecoder(encoding);
  const fatal = new TextDecoder(encoding, { fatal: true });
  const hash = createHash('sha256');
  let valid = 0;
  for (let lead = 0x80; lead <= 0xff; lead++) {
    if (!isLead(lead)) continue;
    for (let trail = 0; trail <= 0xff; trail++) {
      const pair = bytes(lead, trail);
      const text = loose.decode(pair);
      if (text.startsWith('\ufffd')) {
        assert.strictEqual(text, trail < 0x80 ? `\ufffd${String.fromCharCode(trail)}` : '\ufffd');
        assert.throws(() => fatal.decode(pair), invalid);
        continue;
      }
      assert.strictEqual(fatal.decode(pair), text);
      hash.update(`${lead * 256 + trail} ${text.charCodeAt(0)}\n`);
      valid++;
    }
  }
  assert.strictEqual(valid, count);
  assert.strictEqual(hash.digest('hex'), sha256);

  // ASCII, with the bytes that ICU swaps in shift_jis
  for (let byte = 0; byte < 0x80; byte++) {
    const char = String.fromCharCode(byte);
    assert.strictEqual(fatal.decode(bytes(byte)), char);
    assert.strictEqual(fatal.decode(bytes(0xb0, 0xa1, byte)).at(-1), char);
  }
}

for (const [encoding, input, expected] of [
  ['euc-kr', [0x8c, 0x63, 0xbe, 0xe4, 0xb2, 0xe1], '똠얌꿍'],
  ['windows-949', [0x8c, 0x63], '똠'],
  ['euc-kr', [0x80], '\ufffd'],
  ['euc-kr', [0xff], '\ufffd'],
  ['euc-kr', [0xb0], '\ufffd'],
  ['euc-kr', [0xb0, 0xff, 0x41], '\ufffdA'],
  ['shift_jis', [0x93, 0xfa, 0x96, 0x7b], '日本'],
  ['sjis', [0x80, 0xa1, 0xdf], '\x80\uff61\uff9f'],
  ['shift_jis', [0xf0, 0x40], '\ue000'],
  ['shift_jis', [0xa0], '\ufffd'],
  ['shift_jis', [0xfd], '\ufffd'],
  ['shift_jis', [0xa0, 0xa1], '\ufffd\uff61'],
  ['shift_jis', [0xfd, 0xa1], '\ufffd\uff61'],
  ['shift_jis', [0x81], '\ufffd'],
]) {
  assert.strictEqual(new TextDecoder(encoding).decode(bytes(...input)), expected);
  const fatal = new TextDecoder(encoding, { fatal: true });
  if (expected.includes('\ufffd')) {
    assert.throws(() => fatal.decode(bytes(...input)), invalid);
  } else {
    assert.strictEqual(fatal.decode(bytes(...input)), expected);
  }
}

// An error clears a lead byte that is waiting for its trail byte
{
  const fatal = new TextDecoder('euc-kr', { fatal: true });
  assert.throws(() => fatal.decode(bytes(0xff, 0xb0), { stream: true }), invalid);
  assert.strictEqual(fatal.decode(bytes(0xb0, 0xa1)), '가');
}

// Input that is longer than one block of output
for (const start of ['', 'A']) {
  const input = Buffer.concat([Buffer.from(start), Buffer.alloc(16384, bytes(0xb0, 0xa1)), bytes(0xff)]);
  assert.strictEqual(new TextDecoder('euc-kr').decode(input), `${start}${'가'.repeat(8192)}\ufffd`);
}

// Streaming
{
  const decoder = new TextDecoder('euc-kr');
  assert.strictEqual(decoder.decode(bytes(0x41, 0xb0), { stream: true }), 'A');
  assert.strictEqual(decoder.decode(bytes(), { stream: true }), '');
  assert.strictEqual(decoder.decode(bytes(0xa1, 0xb0), { stream: true }), '가');
  assert.strictEqual(decoder.decode(bytes(0x0a), { stream: true }), '\ufffd\n');
  assert.strictEqual(decoder.decode(bytes(0xb0), { stream: true }), '');
  assert.strictEqual(decoder.decode(), '\ufffd');
  assert.strictEqual(decoder.decode(), '');
}
