'use strict';

// zlib.TarParser: the push parser that the rest of the tar API is built on.

require('../common');

const assert = require('node:assert');
const { test } = require('node:test');
const { TarParser, TarEntry } = require('node:zlib');
const { makeTar, header, randomChunks } = require('../common/tar');

function parseAll(chunks, opts = {}) {
  const entries = [];
  const warnings = [];
  let current = null;
  const { skip, ...options } = opts;
  const parser = new TarParser({
    onwarn: (err) => warnings.push(err.code),
    ...options,
    onentry(entry) {
      current = { entry, data: [] };
      entries.push(current);
      return skip ? !skip(entry) : true;
    },
    ondata(chunk) {
      current.data.push(Buffer.from(chunk));
    },
    onentryend() {
      current.ended = true;
    },
  });
  for (const c of chunks) parser.write(c);
  parser.end();
  return { entries: entries.map((e) => ({ ...e, body: Buffer.concat(e.data).toString() })), warnings };
}

const sample = makeTar([
  { name: 'dir/', type: 'dir' },
  { name: 'dir/a.txt', data: 'hello world' },
  { name: 'dir/empty' },
  { name: 'dir/big.bin', data: Buffer.alloc(5000, 'x') },
  { name: 'link', type: 'symlink', linkname: 'dir/a.txt' },
  { name: 'hard', type: 'link', linkname: 'dir/a.txt' },
  { name: 'long', pax: { path: `${'p'.repeat(300)}/file` }, data: 'pax path' },
  { name: 'gnu', gnuLongPath: 'g'.repeat(200), gnuLongLink: 'l'.repeat(150), type: 'symlink', linkname: 'short' },
  { name: 'after', data: 'last' },
]);

test('parses all entry kinds', () => {
  const { entries, warnings } = parseAll([sample]);
  assert.deepStrictEqual(warnings, []);
  assert.deepStrictEqual(entries.map((e) => e.entry.path), [
    'dir/', 'dir/a.txt', 'dir/empty', 'dir/big.bin', 'link', 'hard', `${'p'.repeat(300)}/file`, 'g'.repeat(200),
    'after',
  ]);
  assert.deepStrictEqual(entries.map((e) => e.entry.type), [
    'Directory', 'File', 'File', 'File', 'SymbolicLink', 'Link', 'File', 'SymbolicLink', 'File',
  ]);
  assert.strictEqual(entries[1].body, 'hello world');
  assert.strictEqual(entries[3].body, 'x'.repeat(5000));
  assert.strictEqual(entries[6].body, 'pax path');
  assert.strictEqual(entries[6].entry.pax.path, `${'p'.repeat(300)}/file`);
  assert.strictEqual(entries[7].entry.linkpath, 'l'.repeat(150));
  assert.strictEqual(entries[8].body, 'last');
  assert.ok(entries.every((e) => e.ended));
  assert.ok(entries.every((e) => e.entry instanceof TarEntry));
});

test('entries carry the header fields', () => {
  const tar = makeTar([
    { name: 'f', data: 'abc', mode: 0o640, uid: 12, gid: 34, mtime: 1500000000, uname: 'me', gname: 'us' },
    { name: 'old', format: 'v7', data: 'x' },
    { name: 'name', prefix: 'some/prefix', data: 'y' },
  ]);
  const { entries } = parseAll([tar]);
  const e = entries[0].entry;
  assert.strictEqual(e.size, 3);
  assert.strictEqual(e.mode, 0o640);
  assert.strictEqual(e.uid, 12);
  assert.strictEqual(e.gid, 34);
  assert.strictEqual(e.uname, 'me');
  assert.strictEqual(e.gname, 'us');
  assert.strictEqual(e.mtime.getTime(), 1500000000 * 1000);
  assert.strictEqual(e.atime, null);
  assert.strictEqual(e.ctime, null);
  assert.strictEqual(e.linkpath, '');
  assert.strictEqual(e.pax, null);
  assert.strictEqual(e.offset, 0);
  assert.strictEqual(entries[1].entry.uname, '');
  assert.strictEqual(entries[1].entry.offset, 1024);
  assert.strictEqual(entries[2].entry.path, 'some/prefix/name');
});

test('results do not depend on chunk boundaries', () => {
  const expected = parseAll([sample]).entries.map((e) => [e.entry.path, e.body]);
  for (let seed = 1; seed < 30; seed++) {
    const got = parseAll(randomChunks(sample, seed, seed * 37)).entries.map((e) => [e.entry.path, e.body]);
    assert.deepStrictEqual(got, expected, `seed ${seed}`);
  }
  const bytes = [];
  for (let i = 0; i < sample.length; i++) bytes.push(sample.subarray(i, i + 1));
  assert.deepStrictEqual(parseAll(bytes).entries.map((e) => [e.entry.path, e.body]), expected);
});

test('chunks may be reused by the source after write()', () => {
  // The parser must copy whatever it keeps across write() calls.
  const expected = parseAll([sample]).entries.map((e) => [e.entry.path, e.body]);
  const entries = [];
  let cur = null;
  const parser = new TarParser({
    onentry(e) {
      cur = [e.path, ''];
      entries.push(cur);
    },
    ondata(c) {
      cur[1] += c.toString();
    },
  });
  const scratch = Buffer.alloc(333);
  for (let i = 0; i < sample.length; i += 333) {
    const n = sample.copy(scratch, 0, i, i + 333);
    parser.write(scratch.subarray(0, n));
    scratch.fill(0xaa);
  }
  parser.end();
  assert.deepStrictEqual(entries, expected);
});

test('accepts any ArrayBufferView, and nothing else', () => {
  const paths = [];
  const parser = new TarParser({ onentry: (e) => { paths.push(e.path); } });
  const copy = new Uint8Array(sample);
  parser.write(copy.subarray(0, 1000));
  parser.write(new DataView(copy.buffer, 1000));
  parser.end();
  assert.strictEqual(paths.length, 9);
  assert.throws(() => parser.write('string'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => parser.write(copy.buffer), { code: 'ERR_INVALID_ARG_TYPE' });
});

test('validates its options', () => {
  assert.throws(() => new TarParser(null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ onentry: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ ondata: 'x' }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ onentryend: {} }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ onwarn: true }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ strict: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new TarParser({ maxMetaSize: -1 }), { code: 'ERR_OUT_OF_RANGE' });
  new TarParser().end();
});

test('without ondata every body is skippable', () => {
  const paths = [];
  const parser = new TarParser({ onentry: (e) => { paths.push(e.path); } });
  parser.write(sample.subarray(0, 512 * 2));
  // dir/, then the header of dir/a.txt: its body is skippable.
  assert.strictEqual(parser.skippable, 512);
  assert.throws(() => parser.skip(513), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => parser.skip(-1), { code: 'ERR_OUT_OF_RANGE' });
  parser.skip(512);
  assert.strictEqual(parser.skippable, 0);
  parser.write(sample.subarray(512 * 3));
  parser.end();
  assert.strictEqual(paths.length, 9);
});

test('onentry returning false skips the body', () => {
  const { entries } = parseAll([sample], { skip: (e) => e.path === 'dir/a.txt' });
  assert.strictEqual(entries[1].body, '');
  assert.strictEqual(entries[1].ended, undefined);
  assert.strictEqual(entries[3].body, 'x'.repeat(5000));
});

test('skipBody() drops the rest of a body', () => {
  for (const size of [3, 512, 5000]) {
    for (const step of [100, 512, 100000]) {
      const tar = makeTar([{ name: 'a', data: 'a'.repeat(size) }, { name: 'b', data: 'bb' }]);
      const seen = [];
      const ended = [];
      const skipped = [];
      const parser = new TarParser({
        onentry: (e) => { seen.push([e.path, 0]); },
        ondata(chunk, entry) {
          seen.at(-1)[1] += chunk.length;
          if (entry.path === 'a') skipped.push(parser.skipBody());
        },
        onentryend: (e) => ended.push(e.path),
      });
      assert.strictEqual(parser.skipBody(), false);
      for (let i = 0; i < tar.length; i += step) parser.write(tar.subarray(i, i + step));
      parser.end();
      // The first part of the body is what follows the header in its chunk.
      const first = 512 % step === 0 ? step : step - (512 % step);
      assert.strictEqual(seen[0][1], Math.min(size, first), `${size}/${step}`);
      assert.deepStrictEqual(seen[1], ['b', 2]);
      assert.deepStrictEqual(ended, ['b']);
      assert.deepStrictEqual(skipped, [true]);
    }
  }
});

test('global pax headers apply to the following entries', () => {
  const tar = makeTar([
    { name: 'a', globalPax: { uname: 'everyone', mtime: '1000' } },
    { name: 'b', pax: { mtime: '2000' } },
    { name: 'c' },
  ]);
  const { entries } = parseAll([tar]);
  assert.deepStrictEqual(entries.map((e) => e.entry.uname), ['everyone', 'everyone', 'everyone']);
  assert.deepStrictEqual(entries.map((e) => e.entry.mtime.getTime()), [1000000, 2000000, 1000000]);
  assert.strictEqual(Object.getPrototypeOf(Object.getPrototypeOf(entries[1].entry.pax)), null);
  assert.deepStrictEqual({ ...entries[1].entry.pax }, { uname: 'everyone', mtime: '2000' });
});

test('pax records cannot pollute prototypes', () => {
  const pax = Object.fromEntries([['__proto__', 'polluted'], ['constructor', 'x']]);
  const tar = makeTar([{ name: 'a', pax }]);
  const { entries } = parseAll([tar]);
  assert.strictEqual(Object.getOwnPropertyDescriptor(entries[0].entry.pax, '__proto__').value, 'polluted');
  assert.strictEqual(entries[0].entry.pax.constructor, 'x');
  assert.strictEqual({}.polluted, undefined);
});

test('pax size overrides the header size', () => {
  const tar = makeTar([{ name: 'a', pax: { size: '3' }, size: 0, data: 'abc' }, { name: 'b', data: 'x' }]);
  // The header says 0 but pax says 3: the body is 3 bytes.
  const { entries } = parseAll([tar]);
  assert.strictEqual(entries[0].entry.size, 3);
  assert.strictEqual(entries[0].body, 'abc');
  assert.strictEqual(entries[1].body, 'x');
});

test('times that are not representable are null', () => {
  const rawMtime = Buffer.alloc(12, 0xee);
  rawMtime[0] = 0x80;
  const tar = makeTar([
    { name: 'a', rawMtime },
    { name: 'b', pax: { mtime: '1e300', atime: 'junk', ctime: '12.5' } },
  ]);
  const { entries } = parseAll([tar]);
  assert.strictEqual(entries[0].entry.mtime, null);
  assert.strictEqual(entries[1].entry.mtime.getTime(), 1700000000 * 1000);
  assert.strictEqual(entries[1].entry.atime, null);
  assert.strictEqual(entries[1].entry.ctime.getTime(), 12500);
});

test('truncated archives throw', () => {
  const tar = makeTar([{ name: 'a', data: 'x'.repeat(1000) }], { end: false });
  assert.throws(() => parseAll([tar.subarray(0, 900)]), {
    code: 'ERR_TAR_INVALID_ARCHIVE',
    message: 'invalid tar archive: unexpected end of archive',
    path: 'a',
    position: 900,
  });
  assert.throws(() => parseAll([tar.subarray(0, 300)]), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  const pax = makeTar([{ name: 'a', pax: { path: 'b' } }], { end: false });
  assert.throws(() => parseAll([pax.subarray(0, 1024)]), { code: 'ERR_TAR_INVALID_ARCHIVE' });
});

test('a missing end marker is accepted', () => {
  const tar = makeTar([{ name: 'a', data: 'x' }], { end: false });
  assert.strictEqual(parseAll([tar]).entries.length, 1);
});

test('a missing final padding is accepted', () => {
  const tar = makeTar([{ name: 'a', data: 'xyz' }], { end: false });
  assert.strictEqual(parseAll([tar.subarray(0, 515)]).entries[0].body, 'xyz');
});

test('invalid headers are reported and skipped', () => {
  const bad = header({ name: 'bad' });
  bad[0] = 0x63;
  const tar = makeTar([{ name: 'first' }, { raw: bad }, { name: 'good', data: 'ok' }]);
  const errors = [];
  const { entries } = parseAll([tar], { onwarn: (err) => errors.push(err) });
  assert.strictEqual(errors.length, 1);
  assert.strictEqual(errors[0].code, 'ERR_TAR_INVALID_ENTRY');
  assert.strictEqual(errors[0].position, 512);
  assert.deepStrictEqual(entries.map((e) => e.entry.path), ['first', 'good']);
});

test('strict mode turns warnings into errors', () => {
  const bad = header({ name: 'bad' });
  bad[0] = 0x63;
  assert.throws(() => parseAll([makeTar([{ raw: bad }])], { strict: true }), { code: 'ERR_TAR_INVALID_ENTRY' });
});

test('oversized meta entries are skipped', () => {
  const tar = makeTar([{ name: 'a', pax: { path: 'x'.repeat(2000) }, data: 'body' }]);
  for (const chunks of [[tar], randomChunks(tar, 5, 300)]) {
    const { entries, warnings } = parseAll(chunks, { maxMetaSize: 100 });
    assert.deepStrictEqual(warnings, ['ERR_TAR_INVALID_ENTRY']);
    assert.strictEqual(entries[0].entry.path, 'a');
    assert.strictEqual(entries[0].body, 'body');
  }
});

test('invalid sizes are reported', () => {
  // Too large to be a number.
  const rawSize = Buffer.alloc(12, 0x7f);
  rawSize[0] = 0x80;
  const tar = makeTar([{ name: 'big', rawSize }, { name: 'meta', type: 'pax', rawSize }, { name: 'ok', data: 'x' }]);
  const { entries, warnings } = parseAll([tar]);
  assert.deepStrictEqual(warnings, ['ERR_TAR_INVALID_ENTRY', 'ERR_TAR_INVALID_ENTRY']);
  assert.deepStrictEqual(entries.map((e) => [e.entry.path, e.body]), [['ok', 'x']]);
});

test('a negative size is no size', () => {
  const rawSize = Buffer.alloc(12, 0xff);
  const tar = makeTar([{ name: 'neg', rawSize }, { name: 'meta', type: 'pax', rawSize }, { name: 'ok', data: 'x' }]);
  const { entries, warnings } = parseAll([tar]);
  assert.deepStrictEqual(warnings, []);
  assert.deepStrictEqual(entries.map((e) => [e.entry.path, e.entry.size, e.body]), [['neg', 0, ''], ['ok', 1, 'x']]);
});

test('data after the end marker is ignored', () => {
  const tar = Buffer.concat([makeTar([{ name: 'a', data: 'x' }]), Buffer.from('trailing garbage')]);
  const parser = new TarParser({ onentry() {} });
  assert.strictEqual(parser.done, false);
  parser.write(tar);
  assert.strictEqual(parser.done, true);
  parser.end();
  parser.end();
});

test('base-256 sizes', () => {
  const raw = Buffer.alloc(12);
  raw[0] = 0x80;
  raw.writeUInt32BE(5, 8);
  const tar = makeTar([{ name: 'a', rawSize: raw, data: '12345' }, { name: 'b' }]);
  const { entries } = parseAll([tar]);
  assert.strictEqual(entries[0].body, '12345');
  assert.strictEqual(entries[1].entry.path, 'b');
});

test('headers with signed checksums are accepted', () => {
  const block = header({ name: 'ünï' });
  let signed = 0;
  block.fill(0x20, 148, 156);
  for (let i = 0; i < 512; i++) signed += block[i] > 127 ? block[i] - 256 : block[i];
  block.write(`${signed.toString(8).padStart(6, '0')}\0 `, 148, 8, 'ascii');
  const { entries, warnings } = parseAll([makeTar([{ raw: block }])]);
  assert.deepStrictEqual(warnings, []);
  assert.strictEqual(entries[0].entry.path, 'ünï');
});
