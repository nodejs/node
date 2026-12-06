'use strict';

// zlib.extractTar(), zlib.extractTarSync() and zlib.createTarExtractStream().

const common = require('../common');

const assert = require('node:assert');
const fs = require('node:fs');
const zlib = require('node:zlib');
const { join } = require('node:path');
const { pathToFileURL } = require('node:url');
const { Readable } = require('node:stream');
const { pipeline } = require('node:stream/promises');
const { test } = require('node:test');
const { isMainThread } = require('node:worker_threads');
const tmpdir = require('../common/tmpdir');
const { makeTar, tempDir, randomChunks } = require('../common/tar');

const { extractTar, extractTarSync, createTarExtractStream } = zlib;

tmpdir.refresh();

const big = Buffer.alloc(3 * 1024 * 1024 + 123);
for (let i = 0; i < big.length; i++) big[i] = (i * 31) & 0xff;

const deep = `pkg/${'d'.repeat(120)}/f.txt`;
const sample = makeTar([
  { name: 'pkg/', type: 'dir', mode: 0o755, mtime: 1600000000 },
  { name: 'pkg/a.txt', data: 'hello', mode: 0o640, mtime: 1500000000 },
  { name: 'pkg/bin/run.sh', data: '#!/bin/sh\n', mode: 0o755 },
  { name: 'pkg/empty.txt' },
  { name: 'pkg/big.bin', data: big },
  { name: 'pkg/hard', type: 'link', linkname: 'pkg/a.txt' },
  { name: 'pkg/long', pax: { path: deep }, data: 'deep' },
  { name: 'pkg/ünï.txt', data: 'unicode' },
  { name: 'pkg/private/', type: 'dir', mode: 0o700 },
  // Making symbolic links needs a privilege on Windows.
  ...(common.canCreateSymLink() ? [{ name: 'pkg/link', type: 'symlink', linkname: 'a.txt' }] : []),
]);
const sampleEntries = common.canCreateSymLink() ? 10 : 9;

function check(dir) {
  const p = (x) => join(dir, 'pkg', x);
  assert.strictEqual(fs.readFileSync(p('a.txt'), 'utf8'), 'hello');
  assert.strictEqual(fs.statSync(p('a.txt')).mtimeMs, 1500000000 * 1000);
  assert.strictEqual(fs.readFileSync(p('bin/run.sh'), 'utf8'), '#!/bin/sh\n');
  assert.strictEqual(fs.readFileSync(p('empty.txt')).length, 0);
  assert.ok(fs.readFileSync(p('big.bin')).equals(big));
  assert.strictEqual(fs.statSync(p('hard')).ino, fs.statSync(p('a.txt')).ino);
  assert.strictEqual(fs.readFileSync(join(dir, deep), 'utf8'), 'deep');
  assert.strictEqual(fs.readFileSync(p('ünï.txt'), 'utf8'), 'unicode');
  assert.strictEqual(fs.statSync(join(dir, 'pkg')).mtimeMs, 1600000000 * 1000);
  if (common.canCreateSymLink()) {
    assert.strictEqual(fs.readlinkSync(p('link')), 'a.txt');
  }
  if (!common.isWindows) {
    assert.strictEqual(fs.statSync(p('a.txt')).mode & 0o777, 0o640 & ~process.umask());
    assert.strictEqual(fs.statSync(p('bin/run.sh')).mode & 0o100, 0o100);
    assert.strictEqual(fs.statSync(p('private')).mode & 0o777, 0o700);
  }
}

// Every way to extract: (source, options), where source is a path or a
// Buffer.
const modes = {
  async: (source, options) => extractTar(source, options),
  sync: async (source, options) => extractTarSync(source, options),
  stream: (source, options) => {
    const data = typeof source === 'string' ? fs.readFileSync(source) : source;
    return pipeline(Readable.from(randomChunks(data, 7, 9000)), createTarExtractStream(options));
  },
  readable: (source, options) => {
    const data = typeof source === 'string' ? fs.readFileSync(source) : source;
    return extractTar(Readable.from(randomChunks(data, 3, 70000)), options);
  },
};

for (const { 0: name, 1: run } of Object.entries(modes)) {
  test(`${name}: extracts a file archive`, async () => {
    const dir = tempDir();
    const file = join(dir, 'a.tar');
    fs.writeFileSync(file, sample);
    const out = join(dir, 'out');
    await run(file, { cwd: out });
    check(out);
  });

  test(`${name}: extracts a buffer`, async () => {
    const dir = tempDir();
    await run(sample, { cwd: dir });
    check(dir);
  });

  for (const { 0: kind, 1: compress } of [
    ['gzip', zlib.gzipSync], ['brotli', zlib.brotliCompressSync], ['zstd', zlib.zstdCompressSync],
  ]) {
    test(`${name}: extracts ${kind}`, async () => {
      const dir = tempDir();
      const ext = { gzip: 'tgz', brotli: 'tar.br', zstd: 'tar.zst' }[kind];
      const file = join(dir, `a.${ext}`);
      fs.writeFileSync(file, compress(sample));
      const out = join(dir, 'out');
      await run(file, { cwd: out, compression: kind === 'brotli' ? 'brotli' : undefined });
      check(out);
    });
  }

  test(`${name}: strip and filter`, async () => {
    const dir = tempDir();
    await run(sample, { cwd: dir, strip: 1, filter: (path) => !path.includes('big') });
    assert.strictEqual(fs.readFileSync(join(dir, 'a.txt'), 'utf8'), 'hello');
    assert.strictEqual(fs.existsSync(join(dir, 'big.bin')), false);
    assert.strictEqual(fs.statSync(join(dir, 'hard')).ino, fs.statSync(join(dir, 'a.txt')).ino);
  });

  test(`${name}: replaces existing files, keep and newer`, async () => {
    const dir = tempDir();
    fs.mkdirSync(join(dir, 'pkg'));
    fs.writeFileSync(join(dir, 'pkg/a.txt'), 'old content');
    await run(sample, { cwd: dir });
    assert.strictEqual(fs.readFileSync(join(dir, 'pkg/a.txt'), 'utf8'), 'hello');

    fs.writeFileSync(join(dir, 'pkg/a.txt'), 'mine');
    await run(sample, { cwd: dir, keep: true });
    assert.strictEqual(fs.readFileSync(join(dir, 'pkg/a.txt'), 'utf8'), 'mine');

    // The file on disk is newer than the archive entry.
    await run(sample, { cwd: dir, newer: true });
    assert.strictEqual(fs.readFileSync(join(dir, 'pkg/a.txt'), 'utf8'), 'mine');
    fs.utimesSync(join(dir, 'pkg/a.txt'), 1000, 1000);
    await run(sample, { cwd: dir, newer: true });
    assert.strictEqual(fs.readFileSync(join(dir, 'pkg/a.txt'), 'utf8'), 'hello');
  });

  test(`${name}: an entry replaces a different kind of entry`, async () => {
    const dir = tempDir();
    const tar = makeTar([
      { name: 'x', data: 'file' },
      { name: 'x/', type: 'dir' },
      { name: 'x/inner', data: 'inner' },
      { name: 'y/', type: 'dir' },
      { name: 'y', data: 'now a file' },
    ]);
    await run(tar, { cwd: dir });
    assert.strictEqual(fs.readFileSync(join(dir, 'x/inner'), 'utf8'), 'inner');
    assert.strictEqual(fs.readFileSync(join(dir, 'y'), 'utf8'), 'now a file');
  });

  test(`${name}: a file replaces a symbolic link`, { skip: !common.canCreateSymLink() }, async () => {
    const dir = tempDir();
    const tar = makeTar([
      { name: 'z', type: 'symlink', linkname: 'nowhere' },
      { name: 'z', data: 'replaced link' },
    ]);
    await run(tar, { cwd: dir });
    assert.strictEqual(fs.lstatSync(join(dir, 'z')).isFile(), true);
  });

  test(`${name}: a file replaces a directory that is still being made`, async () => {
    const dir = tempDir();
    const list = [];
    for (let i = 0; i < 300; i++) {
      list.push({ name: `d${i}/`, type: 'dir' }, { name: `d${i}`, data: `file ${i}` });
    }
    await run(makeTar(list), { cwd: dir });
    for (let i = 0; i < 300; i++) {
      assert.strictEqual(fs.readFileSync(join(dir, `d${i}`), 'utf8'), `file ${i}`);
    }
  });

  test(`${name}: noMtime`, async () => {
    const dir = tempDir();
    const before = Date.now() - 10_000;
    await run(sample, { cwd: dir, noMtime: true });
    assert.ok(fs.statSync(join(dir, 'pkg/a.txt')).mtimeMs > before);
  });

  test(`${name}: unsupported entries are warnings`, async () => {
    const dir = tempDir();
    const warnings = [];
    const tar = makeTar([{ name: 'fifo', type: 'fifo' }, { name: 'ok', data: 'x' }]);
    await run(tar, { cwd: dir, onwarn: (err, entry) => warnings.push([err.code, err.message, err.path, entry.path]) });
    assert.deepStrictEqual(warnings, [
      ['ERR_TAR_UNSUPPORTED_FEATURE', "unsupported tar feature: entry type 'FIFO'", 'fifo', 'fifo'],
    ]);
    assert.strictEqual(fs.readFileSync(join(dir, 'ok'), 'utf8'), 'x');
  });

  test(`${name}: truncated archives fail`, async () => {
    const dir = tempDir();
    const tar = makeTar([{ name: 'a', data: 'x'.repeat(3000) }], { end: false }).subarray(0, 2000);
    await assert.rejects(run(tar, { cwd: dir }), { code: 'ERR_TAR_INVALID_ARCHIVE' });
    const file = join(dir, 'trunc.tar');
    fs.writeFileSync(file, makeTar([{ name: 'a', data: big }], { end: false }).subarray(0, 100000));
    await assert.rejects(run(file, { cwd: join(dir, 'o') }), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  });

  test(`${name}: corrupt compressed data fails`, async () => {
    const dir = tempDir();
    const gz = zlib.gzipSync(sample);
    gz[gz.length >> 1] ^= 0xff;
    gz[(gz.length >> 1) + 1] ^= 0xff;
    await assert.rejects(run(gz, { cwd: dir }), { code: 'ERR_TAR_INVALID_ARCHIVE' });
  });

  test(`${name}: many files`, async () => {
    const dir = tempDir();
    const entries = [];
    for (let d = 0; d < 20; d++) {
      for (let f = 0; f < 50; f++) entries.push({ name: `d${d}/sub/f${f}.txt`, data: `${d}-${f}` });
    }
    await run(makeTar(entries), { cwd: dir });
    for (let d = 0; d < 20; d++) {
      for (let f = 0; f < 50; f++) {
        assert.strictEqual(fs.readFileSync(join(dir, `d${d}/sub/f${f}.txt`), 'utf8'), `${d}-${f}`);
      }
    }
  });

  test(`${name}: strict mode fails on the first problem`, async () => {
    const dir = tempDir();
    const tar = makeTar([{ name: '../evil', data: 'x' }, { name: 'after', data: 'y' }]);
    await assert.rejects(run(tar, { cwd: dir, strict: true }), {
      code: 'ERR_TAR_UNSAFE_ENTRY',
      message: "refusing to extract tar entry: path contains '..'",
      path: '../evil',
    });
    const bad = makeTar([{ raw: Buffer.alloc(512, 7) }, { name: 'after', data: 'y' }]);
    await assert.rejects(run(bad, { cwd: dir, strict: true }), { code: 'ERR_TAR_INVALID_ENTRY' });
    // File system errors are fatal too.
    fs.mkdirSync(join(dir, 'full'));
    fs.writeFileSync(join(dir, 'full/file'), '');
    const clash = makeTar([{ name: 'full', data: 'cannot replace a directory that is not empty' }]);
    await assert.rejects(run(clash, { cwd: dir, strict: true }), { code: /^(ENOTEMPTY|EEXIST|EPERM)$/ });
    const warnings = [];
    await run(clash, { cwd: dir, onwarn: (err, entry) => warnings.push([err.code, entry.path]) });
    assert.strictEqual(warnings.length, 1);
    assert.strictEqual(warnings[0][1], 'full');
  });

  test(`${name}: errors thrown by the callbacks stop the extraction`, async () => {
    const dir = tempDir();
    fs.mkdirSync(join(dir, 'full'));
    fs.writeFileSync(join(dir, 'full/file'), '');
    const boom = new Error('boom');
    const thrower = () => { throw boom; };
    // A warning from the parser, from the planning of an entry, and from a
    // file system operation.
    for (const entries of [
      [{ raw: Buffer.alloc(512, 7) }],
      [{ name: '../evil', data: 'x' }],
      [{ name: 'full', data: 'cannot replace a directory that is not empty' }, { name: 'after', data: 'y' }],
    ]) {
      await assert.rejects(run(makeTar(entries), { cwd: dir, onwarn: thrower }), boom);
    }
    await assert.rejects(run(sample, { cwd: dir, filter: thrower }), boom);
    await assert.rejects(run(sample, { cwd: dir, onentry: thrower }), boom);
  });

  test(`${name}: headers cannot make the file system calls throw`, async () => {
    const dir = tempDir();
    const rawMtime = Buffer.alloc(12, 0xee);
    rawMtime[0] = 0x80;
    const warnings = [];
    const tar = makeTar([
      { name: 'time', rawMtime, data: 'a' },
      { name: 'paxtime', pax: { mtime: '1e300', atime: '-1e300' }, data: 'b' },
      { name: 'nul', pax: { path: 'nul\0byte' }, data: 'c' },
      { name: 'owner', pax: { uid: '99999999999999', gid: '99999999999999' }, data: 'd' },
      { name: 'last', data: 'e' },
    ]);
    await run(tar, {
      cwd: dir,
      preserveOwner: true,
      onwarn: (err) => warnings.push(err.message),
    });
    assert.strictEqual(fs.readFileSync(join(dir, 'time'), 'utf8'), 'a');
    assert.strictEqual(fs.readFileSync(join(dir, 'paxtime'), 'utf8'), 'b');
    assert.strictEqual(fs.readFileSync(join(dir, 'owner'), 'utf8'), 'd');
    assert.strictEqual(fs.readFileSync(join(dir, 'last'), 'utf8'), 'e');
    // The owners of the other files may not be settable (not root).
    assert.ok(warnings.includes('refusing to extract tar entry: path contains a null byte'));
  });
}

test('extractTar with jobs: 1 and a small highWaterMark still works', async () => {
  const dir = tempDir();
  await extractTar(sample, { cwd: dir, jobs: 1, highWaterMark: 1 });
  check(dir);
});

test('extracts from an fs.ReadStream, a URL, a web ReadableStream, a Blob and iterables', async () => {
  const dir = tempDir();
  const file = join(dir, 'a.tar');
  fs.writeFileSync(file, sample);
  await extractTar(fs.createReadStream(file), { cwd: join(dir, 'stream') });
  check(join(dir, 'stream'));
  await extractTar(pathToFileURL(file), { cwd: pathToFileURL(join(dir, 'url')) });
  check(join(dir, 'url'));
  extractTarSync(pathToFileURL(file), { cwd: pathToFileURL(join(dir, 'url-sync')) });
  check(join(dir, 'url-sync'));
  await extractTar(new Blob([sample]), { cwd: join(dir, 'blob') });
  check(join(dir, 'blob'));
  await extractTar(Readable.toWeb(Readable.from(randomChunks(sample, 5, 5000))), { cwd: join(dir, 'web') });
  check(join(dir, 'web'));
  await extractTar(randomChunks(zlib.gzipSync(sample), 5, 5000), { cwd: join(dir, 'iterable') });
  check(join(dir, 'iterable'));
  extractTarSync(randomChunks(sample, 5, 5000), { cwd: join(dir, 'iterable-sync') });
  check(join(dir, 'iterable-sync'));
  async function* generate() {
    yield* randomChunks(sample, 6, 50000);
  }
  await extractTar(generate(), { cwd: join(dir, 'generator') });
  check(join(dir, 'generator'));
});

test('large files of an uncompressed archive file are copied in place', async () => {
  // Enough large files to queue for the copy slots, between small ones.
  const dir = tempDir();
  const list = [];
  for (let i = 0; i < 12; i++) {
    list.push({ name: `big/${i}.bin`, data: Buffer.alloc(1024 * 1024 + i * 1000, i + 1), mtime: 1500000000 + i });
    list.push({ name: `small/${i}.txt`, data: `small ${i}` });
  }
  const file = join(dir, 'a.tar');
  fs.writeFileSync(file, makeTar(list));
  await extractTar(file, { cwd: join(dir, 'out') });
  for (let i = 0; i < 12; i++) {
    const data = fs.readFileSync(join(dir, 'out/big', `${i}.bin`));
    assert.strictEqual(data.length, 1024 * 1024 + i * 1000);
    assert.ok(data.every((b) => b === i + 1));
    assert.strictEqual(fs.statSync(join(dir, 'out/big', `${i}.bin`)).mtimeMs, (1500000000 + i) * 1000);
    assert.strictEqual(fs.readFileSync(join(dir, 'out/small', `${i}.txt`), 'utf8'), `small ${i}`);
  }
  // Truncated inside a large file.
  const truncated = join(dir, 'truncated.tar');
  fs.writeFileSync(truncated, fs.readFileSync(file).subarray(0, 512 + 600 * 1024));
  await assert.rejects(extractTar(truncated, { cwd: join(dir, 'out2') }), { code: 'ERR_TAR_INVALID_ARCHIVE' });
});

test('onentry sees every extracted entry', async () => {
  const dir = tempDir();
  const paths = [];
  await extractTar(sample, { cwd: dir, onentry: (e) => paths.push(e.path) });
  assert.strictEqual(paths.length, sampleEntries);
  const filtered = [];
  extractTarSync(sample, { cwd: dir, filter: (p) => p.endsWith('/'), onentry: (e) => filtered.push(e.path) });
  assert.deepStrictEqual(filtered, ['pkg/', 'pkg/private/']);
});

test('cwd defaults to the current directory', { skip: !isMainThread }, async () => {
  const dir = tempDir();
  const previous = process.cwd();
  process.chdir(dir);
  try {
    extractTarSync(makeTar([{ name: 'sync.txt', data: 's' }]));
    await extractTar(makeTar([{ name: 'async.txt', data: 'a' }]));
  } finally {
    process.chdir(previous);
  }
  assert.strictEqual(fs.readFileSync(join(dir, 'sync.txt'), 'utf8'), 's');
  assert.strictEqual(fs.readFileSync(join(dir, 'async.txt'), 'utf8'), 'a');
});

test('arguments are validated', async () => {
  const cwd = tmpdir.path;
  for (const source of [undefined, null, 1, {}]) {
    await assert.rejects(extractTar(source, { cwd }), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => extractTarSync(source, { cwd }), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  const invalid = [
    [{ cwd: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ strip: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ strip: '1' }, 'ERR_INVALID_ARG_TYPE'],
    [{ keep: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ newer: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ noMtime: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ preserveOwner: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ preservePaths: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ chmod: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ uid: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ gid: 2 ** 32 }, 'ERR_OUT_OF_RANGE'],
    [{ umask: 'rwx' }, 'ERR_INVALID_ARG_VALUE'],
    [{ fmode: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ dmode: {} }, 'ERR_INVALID_ARG_TYPE'],
    [{ maxDepth: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ jobs: 0 }, 'ERR_OUT_OF_RANGE'],
    [{ highWaterMark: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ compression: 'xz' }, 'ERR_INVALID_ARG_VALUE'],
    [{ filter: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ onentry: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ onwarn: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ strict: 1 }, 'ERR_INVALID_ARG_TYPE'],
    [{ maxMetaSize: -1 }, 'ERR_OUT_OF_RANGE'],
    [null, 'ERR_INVALID_ARG_TYPE'],
  ];
  for (const { 0: options, 1: code } of invalid) {
    await assert.rejects(extractTar(sample, options), { code });
    assert.throws(() => extractTarSync(sample, options), { code });
    assert.throws(() => createTarExtractStream(options), { code });
  }
});

for (const { 0: name, 1: run } of [['async', extractTar], ['sync', async (s, o) => extractTarSync(s, o)]]) {
  test(`${name}: uid/gid, chmod and default modes`, { skip: common.isWindows }, async () => {
    const dir = tempDir();
    const uid = process.getuid();
    const gid = process.getgid();
    const tar = makeTar([
      { name: 'd/', type: 'dir', mode: 0o777 },
      { name: 'd/f', data: 'x', mode: 0o666 },
      { name: 'd/nomode', data: 'y', mode: 0 },
      { name: 'd/l', type: 'symlink', linkname: 'f' },
      { name: 'ro/', type: 'dir', mode: 0o555 },
      { name: 'ro/inside', data: 'z' },
    ]);
    await run(tar, { cwd: dir, uid, gid, chmod: true, umask: 0o022, fmode: '600' });
    assert.strictEqual(fs.statSync(join(dir, 'd/f')).uid, uid);
    assert.strictEqual(fs.statSync(join(dir, 'd/f')).mode & 0o777, 0o644);
    assert.strictEqual(fs.statSync(join(dir, 'd')).mode & 0o777, 0o755);
    assert.strictEqual(fs.statSync(join(dir, 'd/nomode')).mode & 0o777, 0o600);
    assert.strictEqual(fs.lstatSync(join(dir, 'd/l')).uid, uid);
    // Read-only directories get their mode at the end.
    assert.strictEqual(fs.statSync(join(dir, 'ro')).mode & 0o777, 0o555);
    assert.strictEqual(fs.readFileSync(join(dir, 'ro/inside'), 'utf8'), 'z');
    // So that the temporary directory can be removed.
    fs.chmodSync(join(dir, 'ro'), 0o755);
  });
}

test('symbolic links get their mtime', { skip: !common.canCreateSymLink() || common.isWindows }, async () => {
  const dir = tempDir();
  const tar = makeTar([{ name: 'l', type: 'symlink', linkname: 'nowhere', mtime: 1400000000 }]);
  await extractTar(tar, { cwd: join(dir, 'a') });
  extractTarSync(tar, { cwd: join(dir, 'b') });
  assert.strictEqual(fs.lstatSync(join(dir, 'a/l')).mtimeMs, 1400000000 * 1000);
  assert.strictEqual(fs.lstatSync(join(dir, 'b/l')).mtimeMs, 1400000000 * 1000);
});

test('destroying the extract stream without an error closes the file being written', async () => {
  const dir = tempDir();
  const stream = createTarExtractStream({ cwd: dir });
  const closed = new Promise((resolve) => stream.on('close', resolve));
  // The header of pkg/big.bin and a part of its content.
  stream.write(sample.subarray(0, 512 * 7 + 100000), common.mustCall(() => stream.destroy()));
  await closed;
  assert.strictEqual(fs.statSync(join(dir, 'pkg/big.bin')).size, 100000);
});

test('destroying the extract stream stops the extraction', async () => {
  const dir = tempDir();
  const stream = createTarExtractStream({ cwd: dir });
  const closed = new Promise((resolve) => stream.on('close', resolve));
  stream.on('error', common.mustCall((err) => assert.strictEqual(err.message, 'stop')));
  stream.write(sample.subarray(0, 512 * 3), common.mustCall(() => stream.destroy(new Error('stop'))));
  await closed;
  assert.strictEqual(fs.readFileSync(join(dir, 'pkg/a.txt'), 'utf8'), 'hello');
  assert.strictEqual(fs.existsSync(join(dir, 'pkg/big.bin')), false);
});
