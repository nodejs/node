'use strict';

// zlib.listTar(), zlib.listTarSync() and zlib.tarEntries().

const common = require('../common');

const assert = require('node:assert');
const fs = require('node:fs');
const zlib = require('node:zlib');
const { join } = require('node:path');
const { pathToFileURL } = require('node:url');
const { Readable } = require('node:stream');
const { test } = require('node:test');
const tmpdir = require('../common/tmpdir');
const { makeTar, tempDir, randomChunks } = require('../common/tar');

const { listTar, listTarSync, tarEntries } = zlib;

tmpdir.refresh();

const big = Buffer.alloc(2 * 1024 * 1024 + 7, 'b');
const sample = makeTar([
  { name: 'a/', type: 'dir' },
  { name: 'a/small.txt', data: 'small' },
  { name: 'a/big.bin', data: big },
  { name: 'a/after.txt', data: 'after' },
  { name: 'a/link', type: 'symlink', linkname: 'small.txt' },
]);
const paths = ['a/', 'a/small.txt', 'a/big.bin', 'a/after.txt', 'a/link'];
const pathsOf = (entries) => entries.map((e) => e.path);

test('listTar and listTarSync, from files and inputs', async () => {
  const dir = tempDir();
  const file = join(dir, 'a.tar');
  fs.writeFileSync(file, sample);
  const gz = join(dir, 'a.tgz');
  fs.writeFileSync(gz, zlib.gzipSync(sample));
  const zst = join(dir, 'a.tar.zst');
  fs.writeFileSync(zst, zlib.zstdCompressSync(sample));
  const br = join(dir, 'a.tar.br');
  fs.writeFileSync(br, zlib.brotliCompressSync(sample));
  for (const f of [file, gz, zst, br, pathToFileURL(file)]) {
    assert.deepStrictEqual(pathsOf(await listTar(f)), paths);
    assert.deepStrictEqual(pathsOf(listTarSync(f)), paths);
  }
  assert.deepStrictEqual(pathsOf(await listTar(sample)), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(sample)), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(new Uint8Array(sample))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(new Uint8Array(sample).buffer)), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(randomChunks(sample, 3, 3000))), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(randomChunks(zlib.gzipSync(sample), 3, 3))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(randomChunks(sample, 3, 3000))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(Readable.from(randomChunks(zlib.gzipSync(sample), 3, 100)))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(fs.createReadStream(file))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(fs.createReadStream(gz))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(new Blob([sample]))), paths);
  assert.deepStrictEqual(pathsOf(await listTar(new Blob([sample]).stream())), paths);
});

test('the compression option', async () => {
  const br = zlib.brotliCompressSync(sample);
  assert.deepStrictEqual(pathsOf(await listTar(br, { compression: 'brotli' })), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(br, { compression: 'brotli' })), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(zlib.gzipSync(sample), { compression: true })), paths);
  assert.deepStrictEqual(pathsOf(listTarSync(zlib.zstdCompressSync(sample), { compression: 'zstd' })), paths);
  // Not decompressed: the gzip data is not a tar archive.
  assert.deepStrictEqual(
    listTarSync(zlib.gzipSync(sample, { level: 0 }).subarray(0, 512 * 20), { compression: false, onwarn() {} }), []);
});

test('listTar with onentry and filter', async () => {
  const seen = [];
  const res = await listTar(sample, { filter: (p) => p.endsWith('.txt'), onentry: (e) => seen.push(e.path) });
  assert.strictEqual(res, undefined);
  assert.deepStrictEqual(seen, ['a/small.txt', 'a/after.txt']);
  assert.deepStrictEqual(pathsOf(listTarSync(sample, { filter: (p, e) => e.type === 'SymbolicLink' })), ['a/link']);
});

test('arguments are validated', async () => {
  for (const source of [undefined, null, 1, {}, true]) {
    await assert.rejects(listTar(source), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => listTarSync(source), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  // Sync functions do not take async sources.
  assert.throws(() => listTarSync(Readable.from([sample])), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, { compression: 'bzip2' }), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => listTarSync(sample, { filter: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, { onentry: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, { onwarn: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, { strict: 1 }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(sample, { maxMetaSize: 1.5 }), { code: 'ERR_OUT_OF_RANGE' });
  await assert.rejects(listTar(sample, { compression: 1 }), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => tarEntries(sample, { strict: 'yes' }), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listTarSync(['string']), { code: 'ERR_INVALID_ARG_TYPE' });
  await assert.rejects(listTar(Readable.from(['string'])), { code: 'ERR_INVALID_ARG_TYPE' });
});

test('missing files are reported', async () => {
  const file = join(tmpdir.path, 'does-not-exist.tar');
  await assert.rejects(listTar(file), { code: 'ENOENT' });
  assert.throws(() => listTarSync(file), { code: 'ENOENT' });
  await assert.rejects(tarEntries(file).next(), { code: 'ENOENT' });
});

test('listTar detects truncated files even when seeking', async () => {
  const file = join(tempDir(), 't.tar');
  fs.writeFileSync(file, sample.subarray(0, 512 * 4 + 100000));
  await assert.rejects(listTar(file), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  assert.throws(() => listTarSync(file), { code: 'ERR_TAR_INVALID_ARCHIVE' });
});

test('listTar reads ahead, and drops what it then skips', async () => {
  // Small entries make the reads grow until they read ahead; large ones are
  // then skipped, partly or entirely inside a chunk read ahead.
  const list = [];
  const sizes = [0, 100, 3000, 200 * 1024, 70 * 1024, 129 * 1024, 5 * 1024 * 1024, 1, 600 * 1024, 2 * 1024 * 1024 + 3];
  for (let round = 0; round < 3; round++) {
    for (let i = 0; i < 300; i++) list.push({ name: `r${round}/small-${i}`, data: 'x'.repeat(i * 7) });
    for (const size of sizes) list.push({ name: `r${round}/big-${size}`, data: Buffer.alloc(size, round) });
  }
  const archive = makeTar(list);
  const file = join(tempDir(), 'a.tar');
  fs.writeFileSync(file, archive);
  const expected = list.map((e) => [e.name, e.data.length]);
  assert.deepStrictEqual((await listTar(file)).map((e) => [e.path, e.size]), expected);
  assert.deepStrictEqual(listTarSync(file).map((e) => [e.path, e.size]), expected);
  assert.deepStrictEqual((await listTar(fs.createReadStream(file))).map((e) => [e.path, e.size]), expected);

  // Truncated in the middle of a large entry, at several places.
  for (const cut of [archive.length - 2 * 1024 * 1024, archive.length - 1024 * 1024 - 1,
                     Math.floor(archive.length / 2)]) {
    fs.writeFileSync(file, archive.subarray(0, cut - (cut % 512)));
    await assert.rejects(listTar(file), { code: 'ERR_TAR_INVALID_ARCHIVE' });
    assert.throws(() => listTarSync(file), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  }
});

test('unsupported compressions are rejected', async () => {
  await assert.rejects(listTar(Buffer.from('BZh91AY&SY')), {
    code: 'ERR_TAR_UNSUPPORTED_FEATURE',
    message: 'unsupported tar feature: bzip2 compression',
  });
  assert.throws(() => listTarSync(Buffer.from([0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00])),
                { code: 'ERR_TAR_UNSUPPORTED_FEATURE' });
});

test('corrupt and truncated compressed data is rejected', async () => {
  const gz = zlib.gzipSync(sample);
  const truncated = gz.subarray(0, gz.length >> 1);
  await assert.rejects(listTar(truncated), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  assert.throws(() => listTarSync(truncated), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  const corrupt = Buffer.from(gz);
  corrupt.fill(0xff, 20, 40);
  await assert.rejects(listTar(corrupt), { code: 'ERR_TAR_INVALID_ARCHIVE', message: /gzip decompression failed/ });
  assert.throws(() => listTarSync(corrupt), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  await assert.rejects(listTar(Readable.from([corrupt])), { code: 'ERR_TAR_INVALID_ARCHIVE' });
});

test('highly compressed archives are listed without buffering them', async () => {
  // 64 MiB of zeros in one entry, a few dozen KiB compressed.
  const tar = makeTar([{ name: 'zeros', data: Buffer.alloc(64 * 1024 * 1024) }, { name: 'end', data: 'x' }]);
  const gz = zlib.gzipSync(tar);
  assert.deepStrictEqual(pathsOf(await listTar(gz)), ['zeros', 'end']);
  assert.deepStrictEqual(pathsOf(listTarSync(gz)), ['zeros', 'end']);
  assert.deepStrictEqual(pathsOf(await listTar(Readable.from(randomChunks(gz, 2, 5000)))), ['zeros', 'end']);
});

test('errors of the source stream are reported', async () => {
  const failing = new Readable({
    read() {
      this.push(sample.subarray(0, 1000));
      this.destroy(new Error('boom'));
    },
  });
  await assert.rejects(listTar(failing), { message: 'boom' });
  const closed = new Readable({
    read() {
      this.push(sample.subarray(0, 1000));
      this.destroy();
    },
  });
  await assert.rejects(listTar(closed), { code: 'ERR_TAR_INVALID_ARCHIVE' });
});

test('matches the system tar', { skip: !hasTar() }, async () => {
  const dir = tempDir();
  const src = join(dir, 'src');
  fs.mkdirSync(join(src, 'x'.repeat(120), 'y'.repeat(120)), { recursive: true });
  fs.writeFileSync(join(src, 'x'.repeat(120), 'y'.repeat(120), 'z'.repeat(110)), 'long');
  fs.writeFileSync(join(src, 'plain'), 'u');
  fs.symlinkSync('plain', join(src, 'l'.repeat(150)));
  fs.linkSync(join(src, 'plain'), join(src, 'hardlink'));
  const { execFileSync } = require('node:child_process');
  let checked = 0;
  for (const format of ['gnu', 'gnutar', 'pax', 'ustar', 'v7']) {
    const file = join(dir, `${format}.tar`);
    try {
      // COPYFILE_DISABLE: no AppleDouble entries on macOS, which `tar -t` hides.
      execFileSync('tar', ['-cf', file, `--format=${format}`, '-C', src, '.'],
                   { stdio: 'ignore', env: { ...process.env, COPYFILE_DISABLE: '1' } });
    } catch {
      // Not every tar knows every format, and ustar and v7 cannot store the
      // long names.
      continue;
    }
    const expected = execFileSync('tar', ['-tf', file], { encoding: 'utf8' }).trim().split('\n');
    assert.deepStrictEqual(pathsOf(await listTar(file)), expected, format);
    checked++;
  }
  assert.ok(checked > 0);
});

function hasTar() {
  if (common.isWindows) return false;
  try {
    require('node:child_process').execFileSync('tar', ['--version'], { stdio: 'ignore' });
    return true;
  } catch {
    return false;
  }
}

test('tarEntries() gives the bodies', async () => {
  const got = [];
  for await (const entry of tarEntries(Readable.from(randomChunks(sample, 9, 40000)))) {
    if (entry.path === 'a/big.bin') {
      const data = await entry.body.buffer();
      assert.ok(data.equals(big));
      got.push([entry.path, data.length]);
    } else if (entry.path === 'a/after.txt') {
      got.push([entry.path, await entry.body.text()]);
    } else {
      // Not read: skipped.
      got.push([entry.path]);
    }
  }
  assert.deepStrictEqual(
    got, [['a/'], ['a/small.txt'], ['a/big.bin', big.length], ['a/after.txt', 'after'], ['a/link']]);
});

test('tarEntries() reads files, skipping what is not read', async () => {
  const file = join(tempDir(), 'a.tar');
  fs.writeFileSync(file, sample);
  const got = [];
  for await (const entry of tarEntries(file)) {
    got.push([entry.path, entry.path.endsWith('.txt') ? await entry.body.text('latin1') : null]);
  }
  assert.deepStrictEqual(
    got, [['a/', null], ['a/small.txt', 'small'], ['a/big.bin', null], ['a/after.txt', 'after'], ['a/link', null]]);
  assert.deepStrictEqual(pathsOf(await Array.fromAsync(tarEntries(pathToFileURL(file)))), paths);
  assert.deepStrictEqual(
    pathsOf(await Array.fromAsync(tarEntries(file, { filter: (p) => p.includes('big') }))), ['a/big.bin']);
});

test('tarEntries() can stop early', async () => {
  const file = join(tempDir(), 'a.tar');
  fs.writeFileSync(file, sample);
  let n = 0;
  const iterator = tarEntries(file);
  for await (const entry of iterator) {
    n++;
    if (entry.path === 'a/small.txt') break;
  }
  assert.strictEqual(n, 2);
  assert.deepStrictEqual(await iterator.next(), { __proto__: null, value: undefined, done: true });
  // Never started.
  assert.deepStrictEqual(await tarEntries(file).return(), { __proto__: null, value: undefined, done: true });
});

test('tarEntries() streams a body in chunks', async () => {
  let total = 0;
  for await (const entry of tarEntries(zlib.gzipSync(sample))) {
    for await (const chunk of entry.body) total += chunk.length;
  }
  assert.strictEqual(total, 5 + big.length + 5);
});

test('a body can only be read once', async () => {
  for await (const entry of tarEntries(sample)) {
    if (entry.path !== 'a/small.txt') continue;
    assert.strictEqual(entry.body.done, false);
    assert.strictEqual(await entry.body.text(), 'small');
    assert.strictEqual(entry.body.done, true);
    await assert.rejects(entry.body.buffer(), { code: 'ERR_INVALID_STATE' });
    await assert.rejects(entry.body.text(), { code: 'ERR_INVALID_STATE' });
    await assert.rejects(entry.body[Symbol.asyncIterator]().next(), { code: 'ERR_INVALID_STATE' });
    await entry.body.skip();
  }
});

test('a partly read body is skipped', async () => {
  const got = [];
  for await (const entry of tarEntries(Readable.from(randomChunks(sample, 4, 9000)))) {
    got.push(entry.path);
    if (entry.path === 'a/big.bin') {
      for await (const chunk of entry.body) {
        assert.ok(chunk.length > 0);
        break;
      }
    }
  }
  assert.deepStrictEqual(got, paths);
});

test('tarEntries() reports errors', async () => {
  await assert.rejects(async () => {
    for await (const entry of tarEntries(sample.subarray(0, 3000))) {
      await entry.body.buffer();
    }
  }, { code: 'ERR_TAR_INVALID_ARCHIVE' });
  const bad = makeTar([{ name: 'ok' }, { raw: Buffer.alloc(512, 1) }]);
  await assert.rejects(Array.fromAsync(tarEntries(bad, { strict: true })), { code: 'ERR_TAR_INVALID_ENTRY' });
  const warnings = [];
  assert.deepStrictEqual(
    pathsOf(await Array.fromAsync(tarEntries(bad, { onwarn: (err) => warnings.push(err.code) }))), ['ok']);
  assert.deepStrictEqual(warnings, ['ERR_TAR_INVALID_ENTRY']);
});
