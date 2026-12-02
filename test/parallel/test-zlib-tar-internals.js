// Flags: --expose-internals
'use strict';

// Building blocks of the tar implementation that the public API does not
// reach directly.

require('../common');

const assert = require('node:assert');
const zlib = require('node:zlib');
const { randomBytes } = require('node:crypto');
const { test } = require('node:test');
const { header, paxRecords } = require('../common/tar');

const {
  BLOCK_OK, BLOCK_ZERO, BLOCK_INVALID, HeaderCache, readOctal, readString, verifyChecksum,
} = require('internal/tar/header');
const { PaxRecords, parsePax } = require('internal/tar/pax');
const { SyncDecompressor } = require('internal/tar/decompress');
const { BufferPool } = require('internal/tar/pool');
const { sanitize } = require('internal/tar/paths');

test('readOctal parses octal with padding', () => {
  assert.strictEqual(readOctal(Buffer.from('0000644\0'), 0, 8), 0o644);
  assert.strictEqual(readOctal(Buffer.from('   644 \0'), 0, 8), 0o644);
  assert.strictEqual(readOctal(Buffer.from('\0\0\0\0\0\0\0\0'), 0, 8), 0);
  assert.strictEqual(readOctal(Buffer.from('77777777777\0'), 0, 12), 8589934591);
});

test('readOctal parses base-256 numbers', () => {
  const pos = Buffer.alloc(12);
  pos[0] = 0x80;
  pos.writeUIntBE(2 ** 40 + 5, 6, 6);
  assert.strictEqual(readOctal(pos, 0, 12), 2 ** 40 + 5);

  const neg = Buffer.alloc(8, 0xff);
  assert.strictEqual(readOctal(neg, 0, 8), -1);
  neg[7] = 0xfe;
  assert.strictEqual(readOctal(neg, 0, 8), -2);
});

test('readString stops at NUL and decodes UTF-8', () => {
  const b = Buffer.alloc(20);
  b.write('héllo');
  assert.strictEqual(readString(b, 0, 20), 'héllo');
  assert.strictEqual(readString(Buffer.from('abcdef'), 0, 3), 'abc');
  assert.strictEqual(readString(Buffer.alloc(4), 0, 4), '');
});

test('verifyChecksum, at any alignment', () => {
  const cache = new HeaderCache();
  const block = header({ name: 'a.txt', size: 3 });
  for (let shift = 0; shift < 8; shift++) {
    const buf = Buffer.alloc(1024 + shift);
    block.copy(buf, shift);
    assert.strictEqual(verifyChecksum(buf, shift, cache), BLOCK_OK);
    assert.strictEqual(verifyChecksum(buf, shift + 512, cache), BLOCK_ZERO);
    buf[shift] = 0x62;
    assert.strictEqual(verifyChecksum(buf, shift, cache), BLOCK_INVALID);
  }
  // A block of the largest bytes does not overflow the sum.
  assert.strictEqual(verifyChecksum(Buffer.alloc(512, 0xff), 0, cache), BLOCK_INVALID);
});

test('parsePax', () => {
  const records = parsePax(paxRecords({ 'path': 'ünï/côdé', 'size': '12', 'custom.key': 'a=b\nc' }));
  assert.ok(records instanceof PaxRecords);
  assert.deepStrictEqual({ ...records }, { 'path': 'ünï/côdé', 'size': '12', 'custom.key': 'a=b\nc' });
  // Malformed data stops the parse; what was read is kept.
  for (const junk of ['', '\0\0\0', 'x', '2 a=b\n', '0 a=b\n', '999 a=b\n', '6 abc\n']) {
    const buf = Buffer.concat([paxRecords({ uid: '7' }), Buffer.from(junk)]);
    assert.deepStrictEqual({ ...parsePax(buf) }, { uid: '7' }, JSON.stringify(junk));
  }
});

test('sanitize', () => {
  const warnings = [];
  const run = (path, strip = 0, preservePaths = false, maxDepth = 1024) =>
    sanitize(path, strip, preservePaths, maxDepth, (message) => warnings.push(message));
  assert.strictEqual(run('a/b/c'), 'a/b/c');
  assert.strictEqual(run('a/b/'), 'a/b');
  assert.strictEqual(run('./a//b/./c/'), 'a/b/c');
  assert.strictEqual(run('a/b/c', 1), 'b/c');
  assert.strictEqual(run('a/b/c', 3), null);
  assert.strictEqual(run('a', 1), null);
  assert.strictEqual(run(''), '');
  assert.strictEqual(run('.'), '');
  assert.deepStrictEqual(warnings, []);
  assert.strictEqual(run('/a/b'), 'a/b');
  assert.strictEqual(run('c:/a/b'), 'a/b');
  assert.strictEqual(run('a/../b'), null);
  assert.strictEqual(run('..'), null);
  assert.strictEqual(run('a/b/c', 0, false, 2), null);
  assert.strictEqual(run('a\0b'), null);
  assert.strictEqual(warnings.length, 6);
  assert.strictEqual(run('a/../b', 0, true), 'b');
  assert.strictEqual(run('../../b', 0, true), '../../b');
  assert.deepStrictEqual({ ...run('/a/./b', 0, true) }, { absolute: '/a/b' });
  assert.deepStrictEqual({ ...run('c:/a/b', 0, true) }, { absolute: 'c:/a/b' });
  // Names that only look like dots.
  assert.strictEqual(run('...'), '...');
  assert.strictEqual(run('a/..b/c..'), 'a/..b/c..');
});

// Compressible and incompressible parts, so that output chunks end at all
// sorts of offsets.
const data = Buffer.concat([
  randomBytes(100_003), Buffer.alloc(700_001, 'a'), randomBytes(300_007), Buffer.alloc(5_000_011, 'b'),
]);
const gz = zlib.gzipSync(data);

for (const mode of ['reuse', 'pool', 'fresh']) {
  test(`SyncDecompressor (${mode}): output is complete and stays aligned with its position`, () => {
    const parts = [];
    let produced = 0;
    const pool = mode === 'pool' ? new BufferPool(1024 * 1024) : null;
    let misaligned = 0;
    const dec = new SyncDecompressor('gzip', (chunk) => {
      // The output is at the same offset modulo 512 in memory as in the
      // stream, so that tar headers are always aligned.
      if ((chunk.byteOffset - produced) % 512 !== 0) misaligned++;
      parts.push(Buffer.from(chunk));
      produced += chunk.length;
    }, mode === 'reuse', pool);
    // Odd input slices.
    for (let off = 0; off < gz.length; off += 777) dec.write(gz.subarray(off, off + 777));
    dec.end();
    assert.strictEqual(misaligned, 0);
    assert.ok(Buffer.concat(parts).equals(data));
    assert.strictEqual(dec.produced, data.length);
  });
}

test('SyncDecompressor: every format, early close and errors', () => {
  const run = (kind, input) => {
    const parts = [];
    const dec = new SyncDecompressor(kind, (c) => parts.push(Buffer.from(c)), true);
    try {
      dec.write(input);
      dec.end();
    } finally {
      dec.close();
    }
    return Buffer.concat(parts);
  };
  const a = Buffer.alloc(300_000, 'x');
  const b = randomBytes(50_000);
  const kinds = { gzip: zlib.gzipSync, brotli: zlib.brotliCompressSync, zstd: zlib.zstdCompressSync };
  for (const { 0: kind, 1: compress } of Object.entries(kinds)) {
    for (let i = 0; i < 3; i++) {
      assert.ok(run(kind, compress(a)).equals(a), kind);
      assert.ok(run(kind, compress(b)).equals(b), kind);
      // Closed half way: the next one is not affected.
      const half = new SyncDecompressor(kind, () => {}, true);
      half.write(compress(b).subarray(0, 1000));
      half.close();
      half.close();
      assert.ok(run(kind, compress(b)).equals(b), kind);
    }
    // Corrupt data fails, and the next one still works. (Corrupt random data
    // may not fail: brotli and zstd store it as is, unchecked.)
    const bad = compress(Buffer.from('lorem ipsum dolor sit amet '.repeat(20000)));
    bad.fill(0xff, 4, bad.length - 4);
    assert.throws(() => run(kind, bad), { code: 'ERR_TAR_INVALID_ARCHIVE' });
    assert.ok(run(kind, compress(a)).equals(a), kind);
  }
});

test('BufferPool recycles a buffer once every reference is dropped', () => {
  const pool = new BufferPool(1024, 1);
  const a = pool.get();
  const view = a.subarray(10, 20);
  pool.ref(view);
  pool.release(a);
  assert.notStrictEqual(pool.get(), a);
  pool.release(view);
  assert.strictEqual(pool.get(), a);
  // Buffers that are not from the pool are ignored.
  pool.ref(Buffer.alloc(1));
  pool.release(Buffer.alloc(1));
});
