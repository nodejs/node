'use strict';

// Writing tar archives: TarEntry factories, createTarArchive(),
// createTarArchiveSync() and tarFiles().

const common = require('../common');

const assert = require('node:assert');
const fs = require('node:fs');
const { join } = require('node:path');
const { Readable } = require('node:stream');
const { pipeline } = require('node:stream/promises');
const { spawnSync } = require('node:child_process');
const { test } = require('node:test');
const zlib = require('node:zlib');
const { tempDir } = require('../common/tar');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const { TarEntry } = zlib;

async function collect(stream) {
  const chunks = [];
  for await (const chunk of stream) chunks.push(chunk);
  return Buffer.concat(chunks);
}

function archiveSync(entries) {
  return Buffer.concat([...zlib.createTarArchiveSync(entries)]);
}

const mtime = new Date(1_700_000_000_000);

test('the factories set the fields of the entry', () => {
  const options = { mode: 0o600, mtime, uid: 1, gid: 2, uname: 'u', gname: 'g' };
  const file = TarEntry.create('a.txt', Buffer.from('abc'), options);
  assert.ok(file instanceof TarEntry);
  assert.deepStrictEqual(
    [file.path, file.type, file.size, file.mode, file.mtime, file.uid, file.gid, file.uname, file.gname],
    ['a.txt', 'File', 3, 0o600, mtime, 1, 2, 'u', 'g']);
  const dir = TarEntry.create('d/', new Uint8Array(0));
  assert.deepStrictEqual([dir.type, dir.size, dir.mode], ['Directory', 0, 0o755]);
  assert.ok(dir.mtime instanceof Date);
  const link = TarEntry.createSymlink('l', '../target');
  assert.deepStrictEqual([link.type, link.linkpath, link.mode], ['SymbolicLink', '../target', 0o777]);
  const hard = TarEntry.createLink('h', 'a.txt');
  assert.deepStrictEqual([hard.type, hard.linkpath, hard.mode], ['Link', 'a.txt', 0o644]);
  const stream = TarEntry.createStream('s', [Buffer.from('x')], { size: 1 });
  assert.deepStrictEqual([stream.type, stream.size, stream.mode], ['File', 1, 0o644]);
  assert.strictEqual(TarEntry.create('ab', new Uint16Array([1, 2]).buffer).size, 4);
  assert.strictEqual(TarEntry.create('dv', new DataView(new ArrayBuffer(8), 2, 3)).size, 3);
});

test('the factories validate their arguments', () => {
  const type = { code: 'ERR_INVALID_ARG_TYPE' };
  const value = { code: 'ERR_INVALID_ARG_VALUE' };
  const range = { code: 'ERR_OUT_OF_RANGE' };
  const b = Buffer.alloc(1);
  assert.throws(() => TarEntry.create(1, b), type);
  assert.throws(() => TarEntry.create('', b), value);
  assert.throws(() => TarEntry.create('a\0b', b), value);
  assert.throws(() => TarEntry.create('a', 'string'), type);
  assert.throws(() => TarEntry.create('d/', b), value);
  assert.throws(() => TarEntry.create('a', b, null), type);
  assert.throws(() => TarEntry.create('a', b, { mode: 0o10000 }), range);
  assert.throws(() => TarEntry.create('a', b, { mode: '644' }), type);
  assert.throws(() => TarEntry.create('a', b, { uid: -1 }), range);
  assert.throws(() => TarEntry.create('a', b, { gid: 1.5 }), range);
  assert.throws(() => TarEntry.create('a', b, { uname: 1 }), type);
  assert.throws(() => TarEntry.create('a', b, { gname: 1 }), type);
  assert.throws(() => TarEntry.create('a', b, { mtime: 0 }), type);
  assert.throws(() => TarEntry.create('a', b, { mtime: new Date(NaN) }), value);
  assert.throws(() => TarEntry.createStream('a', [b]), type);
  assert.throws(() => TarEntry.createStream('a', [b], {}), type);
  assert.throws(() => TarEntry.createStream('a', [b], { size: -1 }), range);
  assert.throws(() => TarEntry.createStream('a', null, { size: 1 }), type);
  assert.throws(() => TarEntry.createStream('a', {}, { size: 1 }), type);
  assert.throws(() => TarEntry.createStream('d/', [b], { size: 1 }), value);
  assert.throws(() => TarEntry.createSymlink('a', ''), value);
  assert.throws(() => TarEntry.createSymlink('a', 'b\0'), value);
  assert.throws(() => TarEntry.createLink('a', 1), type);
  assert.throws(() => zlib.createTarArchive(null), type);
  assert.throws(() => zlib.createTarArchive({}), type);
  assert.throws(() => zlib.createTarArchiveSync(Readable.from([])), type);
  assert.throws(() => zlib.tarFiles(1), type);
  assert.throws(() => zlib.tarFiles([], 1), type);
  assert.throws(() => zlib.tarFiles([], { followSymlinks: 1 }), type);
});

test('an archive round-trips through the reader', async () => {
  const entries = () => [
    TarEntry.create('dir/', Buffer.alloc(0), { mtime, mode: 0o700 }),
    TarEntry.create('dir/a.txt', Buffer.from('hello'),
                    { mtime, mode: 0o640, uid: 501, gid: 20, uname: 'me', gname: 'us' }),
    TarEntry.create('empty', Buffer.alloc(0), { mtime }),
    TarEntry.create('block', Buffer.alloc(512, 1), { mtime }),
    TarEntry.createSymlink('dir/link', 'a.txt', { mtime }),
    TarEntry.createLink('dir/hard', 'dir/a.txt', { mtime }),
    TarEntry.createStream('stream', [Buffer.from('ab'), new Uint8Array(0), new Uint8Array([99])], { size: 3, mtime }),
  ];
  const expected = [
    ['Directory', 'dir/', 0, 0o700, '', 0, ''],
    ['File', 'dir/a.txt', 5, 0o640, '', 501, 'me'],
    ['File', 'empty', 0, 0o644, '', 0, ''],
    ['File', 'block', 512, 0o644, '', 0, ''],
    ['SymbolicLink', 'dir/link', 0, 0o777, 'a.txt', 0, ''],
    ['Link', 'dir/hard', 0, 0o644, 'dir/a.txt', 0, ''],
    ['File', 'stream', 3, 0o644, '', 0, ''],
  ];
  const sync = archiveSync(entries());
  const async = await collect(zlib.createTarArchive(entries()));
  assert.ok(sync.equals(async));
  // Three blocks of content, and the two empty blocks of the end.
  assert.strictEqual(sync.length, (7 + 3 + 2) * 512);
  const listed = zlib.listTarSync(sync);
  assert.deepStrictEqual(listed.map((e) => [e.type, e.path, e.size, e.mode, e.linkpath, e.uid, e.uname]), expected);
  for (const entry of listed) {
    assert.strictEqual(entry.mtime.getTime(), mtime.getTime());
    assert.strictEqual(entry.pax, null);
  }
  const contents = {};
  for await (const entry of zlib.tarEntries(async)) {
    if (entry.type === 'File') contents[entry.path] = await entry.body.text();
  }
  assert.deepStrictEqual(contents, {
    'dir/a.txt': 'hello', 'empty': '', 'block': '\x01'.repeat(512), 'stream': 'abc',
  });
});

test('an asynchronous iterable of entries, and asynchronous sources', async () => {
  async function* source() {
    yield Buffer.from('12');
    yield Buffer.from('345');
  }

  async function* entries() {
    yield TarEntry.create('a', Buffer.from('a'));
    yield TarEntry.createStream('b', source(), { size: 5 });
    yield TarEntry.createStream('c', Readable.from([Buffer.from('cc')]), { size: 2 });
  }
  const tar = await collect(zlib.createTarArchive(entries()));
  assert.deepStrictEqual(zlib.listTarSync(tar).map((e) => [e.path, e.size]), [['a', 1], ['b', 5], ['c', 2]]);
});

test('what ustar cannot hold goes to a pax header', () => {
  const split = 'p/'.repeat(60) + 'n'.repeat(90);
  const long = ('y'.repeat(120) + '/').repeat(3) + 'z';
  const exact = 'e'.repeat(100);
  const unsplittable = 'u'.repeat(101);
  const list = zlib.listTarSync(archiveSync([
    TarEntry.create(exact, Buffer.alloc(0)),
    TarEntry.create(split, Buffer.alloc(0)),
    TarEntry.create(long, Buffer.from('x')),
    TarEntry.create(unsplittable, Buffer.alloc(0)),
    TarEntry.create('ünï/côdé', Buffer.alloc(0), { uname: 'üser', gname: 'g'.repeat(40) }),
    TarEntry.create('ids', Buffer.alloc(0), { uid: 2 ** 31, gid: 2 ** 40 }),
    TarEntry.create('old', Buffer.alloc(0), { mtime: new Date(-5000) }),
    TarEntry.createSymlink('link', 't'.repeat(200)),
    TarEntry.createLink('hard', 'lïnk'),
    TarEntry.create('dir', Buffer.alloc(0)),
  ]));
  assert.deepStrictEqual(list.map((e) => e.path),
                         [exact, split, long, unsplittable, 'ünï/côdé', 'ids', 'old', 'link', 'hard', 'dir']);
  assert.deepStrictEqual(list.map((e) => (e.pax === null ? null : Object.keys(e.pax))), [
    null, null, ['path'], ['path'], ['path', 'uname', 'gname'], ['uid', 'gid'], ['mtime'], ['linkpath'], ['linkpath'],
    null,
  ]);
  assert.strictEqual(list[2].size, 1);
  assert.deepStrictEqual([list[4].uname, list[4].gname], ['üser', 'g'.repeat(40)]);
  assert.deepStrictEqual([list[5].uid, list[5].gid], [2 ** 31, 2 ** 40]);
  assert.strictEqual(list[6].mtime.getTime(), -5000);
  assert.strictEqual(list[7].linkpath, 't'.repeat(200));
  assert.strictEqual(list[8].linkpath, 'lïnk');
});

test('a large size is written to the header and to a pax record', () => {
  const size = 2 ** 33 + 5;
  const it = zlib.createTarArchiveSync([TarEntry.createStream('big', [], { size })]);
  const header = it.next().value;
  it.return();
  let seen = null;
  const parser = new zlib.TarParser({ onentry: (entry) => { seen = entry; } });
  parser.write(header);
  assert.strictEqual(seen.size, size);
  assert.strictEqual(seen.pax.size, `${size}`);
  // GNU base-256 in the ustar header itself.
  assert.strictEqual(header[1024 + 124], 0x80);
  assert.strictEqual(header.readUIntBE(1024 + 130, 6), size);
});

test('entries changed after their creation are checked when written', () => {
  const invalid = { code: 'ERR_TAR_INVALID_ENTRY' };
  const make = (change) => {
    const entry = TarEntry.create('a', Buffer.from('a'));
    change(entry);
    return [entry];
  };
  assert.throws(() => archiveSync(make((e) => { e.path = ''; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.path = 'a\0'; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.uid = -1; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.mode = 'x'; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.uname = null; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.mtime = new Date(NaN); })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.type = 'Link'; })), invalid);
  assert.throws(() => archiveSync(make((e) => { e.type = 'SparseFile'; })), { code: 'ERR_TAR_UNSUPPORTED_FEATURE' });
  assert.throws(() => archiveSync([{ path: 'a' }]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => archiveSync([null]), { code: 'ERR_INVALID_ARG_TYPE' });
  // The size of an entry with data is the size of its data.
  const [entry] = zlib.listTarSync(archiveSync(make((e) => { e.size = 100; })));
  assert.strictEqual(entry.size, 1);
  // A directory is written with a slash, and without content.
  const [dir] = zlib.listTarSync(archiveSync(make((e) => { e.type = 'Directory'; })));
  assert.deepStrictEqual([dir.path, dir.size], ['a/', 0]);
});

test('a source that does not match its size fails the archive', async () => {
  const invalid = { code: 'ERR_TAR_INVALID_ENTRY' };
  for (const { 0: size, 1: message } of [[5, /content is 3 bytes, expected 5/], [2, /larger than its size of 2 bytes/]]) {
    assert.throws(() => archiveSync([TarEntry.createStream('a', [Buffer.from('abc')], { size })]),
                  { ...invalid, message });
    const source = Readable.from([Buffer.from('abc')]);
    await assert.rejects(collect(zlib.createTarArchive([TarEntry.createStream('a', source, { size })])),
                         { ...invalid, message });
    assert.strictEqual(source.destroyed, true);
  }
  await assert.rejects(collect(zlib.createTarArchive([TarEntry.createStream('a', ['abc'], { size: 3 })])),
                       { code: 'ERR_INVALID_ARG_TYPE' });
});

test('an entry is serialized once, unless it holds its data', async () => {
  const data = TarEntry.create('a', Buffer.from('a'));
  assert.ok(archiveSync([data]).equals(archiveSync([data])));
  const stream = TarEntry.createStream('s', [Buffer.from('s')], { size: 1 });
  archiveSync([stream]);
  assert.throws(() => archiveSync([stream]), { code: 'ERR_INVALID_STATE' });
  await assert.rejects(collect(zlib.createTarArchive([stream])), { code: 'ERR_INVALID_STATE' });
  // An entry of an archive that was listed has no content.
  const [listed] = zlib.listTarSync(archiveSync([data]));
  assert.throws(() => archiveSync([listed]), { code: 'ERR_INVALID_STATE' });
});

test('createTarArchiveSync() refuses asynchronous sources, and disposes of the entries', () => {
  const first = Readable.from([Buffer.from('a')]);
  const second = Readable.from([Buffer.from('b')]);
  assert.throws(() => archiveSync([
    TarEntry.createStream('a', first, { size: 1 }),
    TarEntry.createStream('b', second, { size: 1 }),
  ]), { code: 'ERR_INVALID_STATE' });
  assert.strictEqual(first.destroyed, true);
  assert.strictEqual(second.destroyed, true);
});

test('an archive that is destroyed disposes of the entries it did not write', async () => {
  const sources = [1, 2, 3].map(() => new Readable({ read() {} }));
  sources[0].push(Buffer.alloc(100));
  const archive = zlib.createTarArchive(sources.map((s, i) => TarEntry.createStream(`f${i}`, s, { size: 1000 })));
  const closed = new Promise((resolve) => archive.on('close', resolve));
  let received = 0;
  archive.on('data', (chunk) => {
    received += chunk.length;
    if (received === 612) archive.destroy();
  });
  await closed;
  assert.strictEqual(received, 612);
  assert.deepStrictEqual(sources.map((s) => s.destroyed), [true, true, true]);
});

test('an asynchronous iterable of entries is told to stop when the archive fails', async () => {
  let finalized = false;
  let produced = 0;
  async function* entries() {
    try {
      while (true) {
        produced++;
        yield TarEntry.createStream(`f${produced}`, [Buffer.from('ab')], { size: 1 });
      }
    } finally {
      finalized = true;
    }
  }
  await assert.rejects(collect(zlib.createTarArchive(entries())), { code: 'ERR_TAR_INVALID_ENTRY' });
  assert.strictEqual(produced, 1);
  assert.strictEqual(finalized, true);
});

test('an entry that was never written can be disposed of', async () => {
  const a = Readable.from([Buffer.from('a')]);
  const b = Readable.from([Buffer.from('b')]);
  const first = TarEntry.createStream('a', a, { size: 1 });
  const second = TarEntry.createStream('b', b, { size: 1 });
  first[Symbol.dispose]();
  first[Symbol.dispose]();
  await second[Symbol.asyncDispose]();
  assert.strictEqual(a.destroyed, true);
  assert.strictEqual(b.destroyed, true);
  assert.throws(() => archiveSync([first]), { code: 'ERR_INVALID_STATE' });
  // Entries without a source: nothing to do.
  TarEntry.create('c', Buffer.from('c'))[Symbol.dispose]();
  await TarEntry.createSymlink('l', 't')[Symbol.asyncDispose]();
});

test('entries read with tarEntries() can be written to another archive', async () => {
  const original = archiveSync([
    TarEntry.create('keep.txt', Buffer.from('keep'), { mtime, mode: 0o600 }),
    TarEntry.create('drop.txt', Buffer.from('drop'), { mtime }),
    TarEntry.create('dir/', Buffer.alloc(0), { mtime }),
    TarEntry.create('dir/big', Buffer.alloc(100_000, 7), { mtime }),
    TarEntry.createSymlink('dir/link', 'big', { mtime }),
  ]);
  async function* filtered() {
    for await (const entry of zlib.tarEntries(zlib.gzipSync(original))) {
      if (entry.path === 'drop.txt') continue;
      entry.path = `renamed/${entry.path}`;
      yield entry;
    }
  }
  const copy = await collect(zlib.createTarArchive(filtered()));
  const contents = [];
  for await (const entry of zlib.tarEntries(copy)) {
    contents.push([entry.type, entry.path, entry.mode, entry.linkpath, (await entry.body.buffer()).length]);
  }
  assert.deepStrictEqual(contents, [
    ['File', 'renamed/keep.txt', 0o600, '', 4],
    ['Directory', 'renamed/dir/', 0o755, '', 0],
    ['File', 'renamed/dir/big', 0o644, '', 100_000],
    ['SymbolicLink', 'renamed/dir/link', 0o777, 'big', 0],
  ]);
});

test('tarFiles() archives files, directories and symbolic links', async (t) => {
  const dir = tempDir(t);
  fs.mkdirSync(join(dir, 'src/sub'), { recursive: true });
  fs.writeFileSync(join(dir, 'src/a.txt'), 'aaa', { mode: 0o640 });
  fs.writeFileSync(join(dir, 'src/empty'), '');
  fs.writeFileSync(join(dir, 'src/sub/big.bin'), Buffer.alloc(200_000, 3));
  fs.utimesSync(join(dir, 'src/a.txt'), 1_600_000_000, 1_600_000_000);
  let symlinks = true;
  try {
    fs.symlinkSync('a.txt', join(dir, 'src/link'));
  } catch {
    symlinks = false;
  }
  const files = new Map([
    [join(dir, 'src/sub'), 'pkg/sub'],
    [join(dir, 'src/a.txt'), 'pkg/a.txt'],
    [join(dir, 'src/empty'), 'pkg/empty'],
    [join(dir, 'src/sub/big.bin'), 'pkg/sub/big.bin'],
  ]);
  if (symlinks) files.set(join(dir, 'src/link'), 'pkg/link');

  const followed = await collect(zlib.tarFiles(files));
  const list = zlib.listTarSync(followed);
  assert.deepStrictEqual(list.map((e) => [e.type, e.path, e.size]), [
    ['Directory', 'pkg/sub/', 0],
    ['File', 'pkg/a.txt', 3],
    ['File', 'pkg/empty', 0],
    ['File', 'pkg/sub/big.bin', 200_000],
    ...(symlinks ? [['File', 'pkg/link', 3]] : []),
  ]);
  assert.strictEqual(list[1].mtime.getTime(), 1_600_000_000_000);
  if (!common.isWindows) {
    assert.strictEqual(list[1].mode, 0o640);
    assert.strictEqual(list[1].uid, process.getuid());
  }

  const out = join(dir, 'out');
  await pipeline(zlib.tarFiles(files, { followSymlinks: false }), zlib.createGzip(),
                 fs.createWriteStream(join(dir, 'out.tgz')));
  await zlib.extractTar(join(dir, 'out.tgz'), { cwd: out, strict: true });
  assert.strictEqual(fs.readFileSync(join(out, 'pkg/a.txt'), 'utf8'), 'aaa');
  assert.ok(fs.readFileSync(join(out, 'pkg/sub/big.bin')).equals(Buffer.alloc(200_000, 3)));
  if (symlinks) assert.strictEqual(fs.readlinkSync(join(out, 'pkg/link')), 'a.txt');
});

test('tarFiles() fails on what it cannot archive, and closes what it opened', async (t) => {
  const dir = tempDir(t);
  fs.writeFileSync(join(dir, 'a'), 'a');
  await assert.rejects(collect(zlib.tarFiles([[join(dir, 'a'), 'a'], [join(dir, 'missing'), 'm']])),
                       { code: 'ENOENT' });
  await assert.rejects(collect(zlib.tarFiles([[join(dir, 'a')]])), { code: 'ERR_INVALID_ARG_TYPE' });
  await assert.rejects(collect(zlib.tarFiles([null])), { code: 'ERR_INVALID_ARG_TYPE' });
  // Destroyed while the first file is open.
  fs.writeFileSync(join(dir, 'big'), Buffer.alloc(1_000_000));
  const archive = zlib.tarFiles([[join(dir, 'big'), 'big'], [join(dir, 'a'), 'a']]);
  const closed = new Promise((resolve) => archive.on('close', resolve));
  archive.once('data', () => archive.destroy());
  await closed;
  fs.rmSync(join(dir, 'big'));
});

test('tarFiles() refuses what is not a regular file', { skip: common.isWindows }, async (t) => {
  const dir = tempDir(t);
  const fifo = join(dir, 'fifo');
  if (spawnSync('mkfifo', [fifo]).status !== 0) return t.skip('mkfifo is not available');
  await assert.rejects(collect(zlib.tarFiles([[fifo, 'fifo']])), { code: 'ERR_TAR_UNSUPPORTED_FEATURE' });
});

test('the system tar reads what createTarArchive() writes', async (t) => {
  if (spawnSync('tar', ['--version']).status !== 0) return t.skip('tar is not available');
  const dir = tempDir(t);
  const long = ('long-directory-name/'.repeat(10)) + 'file.txt';
  const file = join(dir, 'a.tar');
  await pipeline(zlib.createTarArchive([
    TarEntry.create('pkg/', Buffer.alloc(0)),
    TarEntry.create('pkg/a.txt', Buffer.from('hello')),
    TarEntry.create(`pkg/${long}`, Buffer.from('long')),
    TarEntry.createStream('pkg/s.bin', [Buffer.alloc(70_000, 9)], { size: 70_000 }),
  ]), fs.createWriteStream(file));
  const out = join(dir, 'out');
  fs.mkdirSync(out);
  const r = spawnSync('tar', ['-xf', 'a.tar', '-C', 'out'], { cwd: dir, encoding: 'utf8' });
  assert.strictEqual(r.status, 0, r.stderr);
  assert.strictEqual(fs.readFileSync(join(out, 'pkg/a.txt'), 'utf8'), 'hello');
  assert.strictEqual(fs.readFileSync(join(out, 'pkg', long), 'utf8'), 'long');
  assert.ok(fs.readFileSync(join(out, 'pkg/s.bin')).equals(Buffer.alloc(70_000, 9)));
});
