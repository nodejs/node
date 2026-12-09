'use strict';

// Archives that tar implementations read differently from one another: when
// two readers disagree on where the next header is, or on the name of an
// entry, an archive shows different files to different tools. These cases
// are read the way node-tar reads them, as npm packages are made for it.

require('../common');

const assert = require('node:assert');
const { test } = require('node:test');
const zlib = require('node:zlib');
const { header, makeTar, paxRecords } = require('../common/tar');

function pad(data) {
  const rest = data.length % 512;
  return rest === 0 ? data : Buffer.concat([data, Buffer.alloc(512 - rest)]);
}

function meta(type, data, format = 'ustar') {
  return Buffer.concat([header({ name: 'meta', type, size: data.length, format }), pad(data)]);
}

const longPath = (name) => meta('gnuLongPath', Buffer.from(`${name}\0`), 'gnu');
const longLink = (name) => meta('gnuLongLink', Buffer.from(`${name}\0`), 'gnu');
const pax = (records) => meta('pax', paxRecords(records));

function field(text) {
  const buf = Buffer.alloc(12);
  buf.write(text, 'latin1');
  return buf;
}

// Lists an archive: the entries as "Type:path:size", and the warnings.
function list(tar) {
  const warnings = [];
  const entries = zlib.listTarSync(tar, { onwarn: (err) => warnings.push(err.message) });
  return { entries: entries.map((e) => `${e.type}:${e.path}:${e.size}`), warnings, raw: entries };
}

const next = { name: 'next', data: 'n' };
// A header where the body of the entry before it would be.
const smuggled = { raw: header({ name: 'smuggled', size: 0 }) };

test('a directory has no body, whatever its size says', () => {
  for (const entry of [{ size: 512 }, { pax: { size: '512' } }]) {
    const tar = makeTar([{ name: 'd/', type: 'dir', ...entry }, smuggled, next]);
    const { entries, warnings } = list(tar);
    assert.deepStrictEqual(entries, ['Directory:d/:0', 'File:smuggled:0', 'File:next:1']);
    assert.deepStrictEqual(warnings, []);
    zlib.listTarSync(tar, { strict: true });
  }
});

test('a file whose path ends with a slash is a directory', () => {
  // Old archives have no directory type.
  assert.deepStrictEqual(list(makeTar([{ name: 'dir/', format: 'v7' }, next])).entries,
                         ['Directory:dir/:0', 'File:next:1']);
  // The path that counts is the one that the entry ends up with.
  const file = makeTar([{ name: 'f', size: 512 }, smuggled, next]);
  for (const tar of [
    makeTar([{ name: 'reg/', size: 512 }, smuggled, next]),
    Buffer.concat([pax({ path: 'reg/' }), file]),
    Buffer.concat([longPath('reg/'), file]),
  ]) {
    assert.deepStrictEqual(list(tar).entries, ['Directory:reg/:0', 'File:smuggled:0', 'File:next:1']);
  }
  // Only files: a link keeps its type.
  const [link] = zlib.listTarSync(makeTar([{ name: 'l/', type: 'symlink', linkname: 't' }]));
  assert.strictEqual(link.type, 'SymbolicLink');
});

test('numeric header fields are read up to the first byte that is not a digit', () => {
  for (const { 0: text, 1: size } of [
    ['00000000005\0', 5],
    ['00000000005 ', 5],
    ['000000000005', 5],
    ['       5\0', 5],
    ['\t 5\0', 5],
    ['5\0', 5],
    ['5 \0', 5],
    ['+0000000005', 5],
    // A space, or anything else, ends the number.
    ['0000000000 5', 0],
    ['5 5\0', 5],
    ['0000008\0', 0],
    ['0x00000005\0', 0],
    // So does a NUL: what follows it is not read.
    ['\0\0\x005', 0],
    ['5\x005', 5],
    // No digits at all.
    ['\0', 0],
    ['           \0', 0],
    // A negative size is no size.
    ['-0000000005', 0],
  ]) {
    const tar = makeTar([{ name: 'a', data: size === 5 ? 'AAAAA' : '', rawSize: field(text) }, next]);
    const { entries, warnings } = list(tar);
    assert.deepStrictEqual(entries, [`File:a:${size}`, 'File:next:1'], JSON.stringify(text));
    assert.deepStrictEqual(warnings, [], JSON.stringify(text));
  }
  const negative = Buffer.alloc(12, 0xff);
  assert.deepStrictEqual(list(makeTar([{ name: 'a', rawSize: negative }, next])).entries,
                         ['File:a:0', 'File:next:1']);
});

test('an empty pax size is zero', () => {
  const tar = makeTar([{ name: 'a', size: 512, pax: { size: '' } }, smuggled, next]);
  assert.deepStrictEqual(list(tar).entries, ['File:a:0', 'File:smuggled:0', 'File:next:1']);
});

test('a global extended header does not set the path of the entries', () => {
  const tar = makeTar([
    { name: 'a', data: 'x', globalPax: { path: 'G', uid: '7', comment: 'c' } },
    { name: 'b', data: 'y' },
    { name: 'c', data: 'z', pax: { path: 'local', uid: '9' } },
  ]);
  const { raw, warnings } = list(tar);
  assert.deepStrictEqual(raw.map((e) => [e.path, e.uid]), [['a', 7], ['b', 7], ['local', 9]]);
  assert.deepStrictEqual(warnings, []);
  // The records are still there to be read.
  assert.deepStrictEqual({ ...raw[0].pax }, { path: 'G', uid: '7', comment: 'c' });
  // A link path does apply, to every entry, but one that has its own in an
  // extended header.
  const links = makeTar([
    { name: 'a', data: 'x', globalPax: { linkpath: 'G' } },
    { name: 'l', type: 'symlink', linkname: 't' },
    { name: 'm', type: 'symlink', linkname: 't', pax: { linkpath: 'local' } },
    { name: 'n', type: 'symlink', linkname: 't', gnuLongLink: 'long' },
  ]);
  assert.deepStrictEqual(zlib.listTarSync(links).map((e) => e.linkpath), ['G', 'G', 'local', 'long']);
  // The size is not a name: it applies, unless the entry has its own.
  const sized = makeTar([
    { name: 'a', size: 0, data: 'AAAAA', globalPax: { size: '5' } },
    { name: 'b', size: 0, data: 'BB', pax: { size: '2' } },
    { name: 'c', size: 0, data: 'CCCCC' },
  ]);
  assert.deepStrictEqual(list(sized).entries, ['File:a:5', 'File:b:2', 'File:c:5']);
});

test('of a GNU long name and a pax path, the last one wins', () => {
  const file = makeTar([{ name: 'short', data: 'x' }]);
  for (const { 0: parts, 1: path } of [
    [[longPath('gnu'), pax({ path: 'pax' })], 'pax'],
    [[pax({ path: 'pax' }), longPath('gnu')], 'gnu'],
    [[longPath('first'), longPath('second')], 'second'],
    [[pax({ path: 'first' }), pax({ path: 'second' })], 'second'],
    [[longPath('gnu'), pax({ uid: '5' })], 'gnu'],
    [[longPath('gnu'), pax({ path: 'pax' }), longPath('again')], 'again'],
  ]) {
    const tar = Buffer.concat([...parts, file]);
    const { entries, warnings } = list(tar);
    assert.deepStrictEqual(entries, [`File:${path}:1`]);
    assert.deepStrictEqual(warnings, []);
  }
  const link = makeTar([{ name: 'l', type: 'symlink', linkname: 'short' }]);
  for (const { 0: parts, 1: linkpath, 2: path } of [
    [[longLink('gnu'), pax({ linkpath: 'pax' })], 'pax', 'l'],
    [[pax({ linkpath: 'pax' }), longLink('gnu')], 'gnu', 'l'],
    [[longLink('one'), longLink('two')], 'two', 'l'],
    [[longLink('gnu'), pax({ path: 'p' })], 'gnu', 'p'],
    [[longPath('long'), longLink('gnu')], 'gnu', 'long'],
    [[longLink('gnu'), longPath('long')], 'gnu', 'long'],
  ]) {
    const [entry] = zlib.listTarSync(Buffer.concat([...parts, link]));
    assert.deepStrictEqual([entry.linkpath, entry.path], [linkpath, path]);
  }
});

test('a link needs a link path, and nothing else can have one', () => {
  const invalid = { code: 'ERR_TAR_INVALID_ENTRY' };
  for (const { 0: tar, 1: warning } of [
    [makeTar([{ name: 's', type: 'symlink' }, next]), 'linkpath required'],
    [makeTar([{ name: 'h', type: 'link' }, next]), 'linkpath required'],
    [makeTar([{ name: 'f', linkname: 'stray' }, next]), 'linkpath forbidden'],
    [makeTar([{ name: 'd/', type: 'dir', linkname: 'stray' }, next]), 'linkpath forbidden'],
    [makeTar([{ name: 'f', pax: { linkpath: 'stray' } }, { name: 'l', type: 'symlink', linkname: 't' }, next]),
     'linkpath forbidden'],
    [Buffer.concat([longLink('stray'), makeTar([{ name: 'f' }, { name: 'l', type: 'symlink', linkname: 't' }, next])]),
     'linkpath forbidden'],
  ]) {
    const { entries, warnings } = list(tar);
    assert.strictEqual(entries.at(-1), 'File:next:1');
    assert.strictEqual(entries.length, tar.length > 2560 ? 2 : 1);
    assert.deepStrictEqual(warnings, [`invalid tar entry: ${warning}`]);
    assert.throws(() => zlib.listTarSync(tar, { strict: true }), invalid);
  }
});

test('an entry without a path is dropped', () => {
  const required = 'invalid tar entry: path is required';
  const tar = makeTar([{ name: '' }, next]);
  assert.deepStrictEqual(list(tar).entries, ['File:next:1']);
  assert.deepStrictEqual(list(tar).warnings, [required]);
  assert.throws(() => zlib.listTarSync(tar, { strict: true }), { code: 'ERR_TAR_INVALID_ENTRY' });
  // What follows its header is read as a header, not skipped as its body.
  const body = makeTar([{ name: '', size: 512 }, smuggled, next]);
  assert.deepStrictEqual(list(body).entries, ['File:smuggled:0', 'File:next:1']);
});

test('extended headers stay pending when their entry is dropped', () => {
  const required = 'invalid tar entry: path is required';
  // An empty path in an extended header is a path: the entry has none. The
  // header then applies to the next entry, and so on.
  for (const tar of [
    makeTar([{ name: 'ustar-name', pax: { path: '' } }, { name: 'other' }]),
    Buffer.concat([longPath(''), makeTar([{ name: 'short' }, { name: 'other' }])]),
  ]) {
    assert.deepStrictEqual(list(tar).entries, []);
    assert.deepStrictEqual(list(tar).warnings, [required, required]);
  }
  const tar = Buffer.concat([
    pax({ uid: '5' }),
    longPath('long'),
    makeTar([{ name: 'bad', linkname: 'stray' }, next]),
  ]);
  const { raw, warnings } = list(tar);
  assert.deepStrictEqual(raw.map((e) => [e.path, e.uid]), [['long', 5]]);
  assert.deepStrictEqual(warnings, ['invalid tar entry: linkpath forbidden']);
});
