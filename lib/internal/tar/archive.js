'use strict';

// Archive serialization: `createTarArchive()`, `createTarArchiveSync()` and
// the `tarFiles()` on-disk variant. Entries are written as ustar headers,
// preceded by a pax extended header for what ustar cannot hold: long or
// non-ASCII names, large sizes and identifiers, times out of range. The
// archive can be compressed as it is written, in blocks that are compressed
// in parallel.

const {
  ArrayPrototypePush,
  ArrayPrototypeShift,
  DatePrototypeGetTime,
  MathFloor,
  MathMin,
  NumberIsSafeInteger,
  Promise,
  PromisePrototypeThen,
  SafePromiseRace,
  StringPrototypeEndsWith,
  StringPrototypeIncludes,
  SymbolAsyncDispose,
  SymbolAsyncIterator,
  SymbolDispose,
  SymbolIterator,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_STATE,
    ERR_TAR_INVALID_ENTRY,
    ERR_TAR_UNSUPPORTED_FEATURE,
  },
} = require('internal/errors');
const {
  validateBoolean,
  validateInteger,
  validateObject,
  validateOneOf,
  validateString,
} = require('internal/validators');
const { isUint8Array } = require('internal/util/types');
const { Buffer } = require('buffer');
const {
  TarEntry,
  getData,
  hasSource,
  hasSyncSource,
  isTarEntry,
  takeSource,
} = require('internal/tar/entry');

const BLOCK_SIZE = 512;
const NAME_LEN = 100;
const PREFIX_LEN = 155;
const LINKNAME_LEN = 100;
const USER_LEN = 32;
// The largest values of the 8 and 12 byte octal fields.
const MAX_OCTAL_8 = 0o7777777;
const MAX_OCTAL_12 = 0o77777777777;

const TYPE_FILE = 0x30;
const TYPE_PAX = 0x78;
const typeFlags = {
  __proto__: null,
  File: TYPE_FILE,
  ContiguousFile: TYPE_FILE,
  Link: 0x31,
  SymbolicLink: 0x32,
  CharacterDevice: 0x33,
  BlockDevice: 0x34,
  Directory: 0x35,
  FIFO: 0x36,
};

// With the `compression` option, the archive is cut into blocks of this
// size. Each one is compressed on its own, on the thread pool, into one
// member of a multi-member gzip stream, with this many of them in flight.
const COMPRESSION_BLOCK_SIZE = 1024 * 1024;
const COMPRESSION_PARALLELISM = 8;

// tarFiles() reads a regular file of at most this size whole, and streams a
// larger one.
const SMALL_FILE_SIZE = 1024 * 1024;
// How far tarFiles() works ahead of the entry being written: this many
// files, and no new one once this much content is waiting in memory. The
// files that are already being read then are not held back, so what waits
// can reach READ_AHEAD_ENTRIES files of SMALL_FILE_SIZE bytes.
const READ_AHEAD_ENTRIES = 16;
const READ_AHEAD_BYTES = 8 * 1024 * 1024;

let fs;
let Readable;

// `internal/tar` is required from `lib/zlib.js`: the public facade is not
// populated yet when this module loads.
let zlib;
function lazyZlib() {
  zlib ??= require('zlib');
  return zlib;
}

function isAscii(buf) {
  for (let i = 0; i < buf.length; i++) {
    if (buf[i] >= 0x80) return false;
  }
  return true;
}

// Writes an octal field, or GNU base-256 when the value does not fit (a pax
// record then holds it too).
function writeNumber(block, off, len, value) {
  const max = len === 8 ? MAX_OCTAL_8 : MAX_OCTAL_12;
  if (value < 0) value = 0;
  if (value <= max) {
    let i = off + len - 2;
    while (i >= off) {
      block[i--] = 0x30 + (value % 8);
      value = MathFloor(value / 8);
    }
    return;
  }
  block[off] = 0x80;
  for (let i = off + len - 1; i > off && value > 0; i--) {
    block[i] = value % 256;
    value = MathFloor(value / 256);
  }
}

function writeChecksum(block) {
  let sum = 8 * 0x20;
  for (let i = 0; i < BLOCK_SIZE; i++) sum += block[i];
  for (let i = 153; i >= 148; i--) {
    block[i] = 0x30 + (sum % 8);
    sum = MathFloor(sum / 8);
  }
  block[154] = 0;
  block[155] = 0x20;
}

function writeMagic(block) {
  block.write('ustar\x0000', 257, 'latin1');
}

// One pax record: "<length> <key>=<value>\n", where the length counts the
// whole record, its own digits included.
function paxRecord(key, value) {
  const body = Buffer.from(` ${key}=${value}\n`);
  let length = body.length + 1;
  while (`${length}`.length + body.length !== length) {
    length = `${length}`.length + body.length;
  }
  return Buffer.concat([Buffer.from(`${length}`), body]);
}

function invalidEntry(entry, reason) {
  return new ERR_TAR_INVALID_ENTRY(`${reason} (${typeof entry.path === 'string' ? entry.path : 'entry'})`);
}

function checkString(entry, name, allowEmpty) {
  const value = entry[name];
  if (typeof value !== 'string' || (!allowEmpty && value === '') || StringPrototypeIncludes(value, '\0')) {
    throw invalidEntry(entry, `invalid ${name}`);
  }
  return value;
}

function checkNumber(entry, name) {
  const value = entry[name];
  if (!NumberIsSafeInteger(value) || value < 0) {
    throw invalidEntry(entry, `invalid ${name}`);
  }
  return value;
}

// The header blocks of an entry whose content is `size` bytes: a ustar
// header, after a pax extended header when one is needed.
function encodeHeader(entry, size) {
  const flag = typeFlags[entry.type];
  if (flag === undefined) {
    throw new ERR_TAR_UNSUPPORTED_FEATURE(`cannot write an entry of type ${entry.type}`);
  }
  let path = checkString(entry, 'path', false);
  if (flag === 0x35 && !StringPrototypeEndsWith(path, '/')) path += '/';
  const hasLink = flag === 0x31 || flag === 0x32;
  const linkpath = hasLink ? checkString(entry, 'linkpath', false) : '';
  const uname = checkString(entry, 'uname', true);
  const gname = checkString(entry, 'gname', true);
  const uid = checkNumber(entry, 'uid');
  const gid = checkNumber(entry, 'gid');
  const mode = checkNumber(entry, 'mode') & 0o7777;
  const mtime = entry.mtime;
  // Whole seconds; a time that the parser could not represent is the epoch.
  const seconds = mtime === null ? 0 : MathFloor(DatePrototypeGetTime(mtime) / 1000);
  if (!NumberIsSafeInteger(seconds)) throw invalidEntry(entry, 'invalid mtime');

  const block = Buffer.alloc(BLOCK_SIZE);
  const records = [];

  const pathBytes = Buffer.from(path);
  let fits = false;
  if (isAscii(pathBytes)) {
    if (pathBytes.length <= NAME_LEN) {
      pathBytes.copy(block, 0);
      fits = true;
    } else {
      // Split at a slash: what comes before goes to the prefix field.
      const min = pathBytes.length - NAME_LEN - 1;
      for (let i = min > 1 ? min : 1; i <= PREFIX_LEN && i < pathBytes.length - 1; i++) {
        if (pathBytes[i] === 0x2f) {
          pathBytes.copy(block, 345, 0, i);
          pathBytes.copy(block, 0, i + 1);
          fits = true;
          break;
        }
      }
    }
  }
  if (!fits) {
    ArrayPrototypePush(records, paxRecord('path', path));
    pathBytes.copy(block, 0, 0, NAME_LEN);
  }

  if (hasLink) {
    const linkBytes = Buffer.from(linkpath);
    if (linkBytes.length > LINKNAME_LEN || !isAscii(linkBytes)) {
      ArrayPrototypePush(records, paxRecord('linkpath', linkpath));
    }
    linkBytes.copy(block, 157, 0, LINKNAME_LEN);
  }

  const unameBytes = Buffer.from(uname);
  if (unameBytes.length > USER_LEN || !isAscii(unameBytes)) {
    ArrayPrototypePush(records, paxRecord('uname', uname));
  }
  unameBytes.copy(block, 265, 0, USER_LEN);
  const gnameBytes = Buffer.from(gname);
  if (gnameBytes.length > USER_LEN || !isAscii(gnameBytes)) {
    ArrayPrototypePush(records, paxRecord('gname', gname));
  }
  gnameBytes.copy(block, 297, 0, USER_LEN);

  if (uid > MAX_OCTAL_8) ArrayPrototypePush(records, paxRecord('uid', uid));
  if (gid > MAX_OCTAL_8) ArrayPrototypePush(records, paxRecord('gid', gid));
  if (size > MAX_OCTAL_12) ArrayPrototypePush(records, paxRecord('size', size));
  if (seconds < 0 || seconds > MAX_OCTAL_12) ArrayPrototypePush(records, paxRecord('mtime', seconds));

  writeNumber(block, 100, 8, mode);
  writeNumber(block, 108, 8, uid);
  writeNumber(block, 116, 8, gid);
  writeNumber(block, 124, 12, size);
  writeNumber(block, 136, 12, seconds);
  block[156] = flag;
  writeMagic(block);
  if (flag === 0x33 || flag === 0x34) {
    writeNumber(block, 329, 8, checkNumber(entry, 'devmajor'));
    writeNumber(block, 337, 8, checkNumber(entry, 'devminor'));
  } else {
    writeNumber(block, 329, 8, 0);
    writeNumber(block, 337, 8, 0);
  }
  writeChecksum(block);

  if (records.length === 0) return block;

  const data = Buffer.concat(records);
  const pax = Buffer.alloc(BLOCK_SIZE);
  // Readers that know pax ignore this name; the others extract the records
  // as a file with it.
  const name = Buffer.from(`PaxHeader/${path}`).subarray(0, NAME_LEN);
  for (let i = 0; i < name.length; i++) pax[i] = name[i] < 0x80 ? name[i] : 0x5f;
  writeNumber(pax, 100, 8, 0o644);
  writeNumber(pax, 108, 8, 0);
  writeNumber(pax, 116, 8, 0);
  writeNumber(pax, 124, 12, data.length);
  writeNumber(pax, 136, 12, seconds > MAX_OCTAL_12 ? 0 : seconds);
  pax[156] = TYPE_PAX;
  writeMagic(pax);
  writeNumber(pax, 329, 8, 0);
  writeNumber(pax, 337, 8, 0);
  writeChecksum(pax);
  return Buffer.concat([pax, data, padding(data.length), block]);
}

// What completes `size` bytes to a whole block. A new buffer each time: the
// chunks are handed to the consumer.
function padding(size) {
  const rest = size % BLOCK_SIZE;
  return Buffer.alloc(rest === 0 ? 0 : BLOCK_SIZE - rest);
}

const CONTENT_NONE = 0;
const CONTENT_DATA = 1;
const CONTENT_SOURCE = 2;
const CONTENT_BODY = 3;

// Where the content of an entry comes from. Only files have content.
function contentKind(entry) {
  if (!isTarEntry(entry)) {
    throw new ERR_INVALID_ARG_TYPE('entry', 'TarEntry', entry);
  }
  if (typeFlags[entry.type] !== TYPE_FILE) return CONTENT_NONE;
  if (getData(entry) !== null) return CONTENT_DATA;
  if (hasSource(entry)) return CONTENT_SOURCE;
  if (entry.size === 0) return CONTENT_NONE;
  // An entry read by tarEntries(), whose body was not consumed.
  const body = entry.body;
  if (body !== null && typeof body === 'object' && typeof body[SymbolAsyncIterator] === 'function' &&
      body.done === false) {
    return CONTENT_BODY;
  }
  throw new ERR_INVALID_STATE(`The entry has no content to serialize (${entry.path})`);
}

function checkChunk(entry, chunk, written, size) {
  if (!isUint8Array(chunk)) {
    throw new ERR_INVALID_ARG_TYPE('chunk', ['Buffer', 'Uint8Array'], chunk);
  }
  if (written + chunk.length > size) {
    throw invalidEntry(entry, `content is larger than its size of ${size} bytes`);
  }
}

function checkEnd(entry, written, size) {
  if (written !== size) {
    throw invalidEntry(entry, `content is ${written} bytes, expected ${size}`);
  }
}

function endOfArchive() {
  return Buffer.alloc(2 * BLOCK_SIZE);
}

// Disposes of the entries that an interrupted serialization did not reach.
// Entries given to an archive are owned by it, and a streaming entry may hold
// a file descriptor. A lazy asynchronous source is told to stop instead:
// pulling its remaining entries could open as many files just to close them.
async function disposeQueuedEntries(iterator, isAsync) {
  if (isAsync) {
    if (typeof iterator.return === 'function') await iterator.return();
    return;
  }
  for (let next = iterator.next(); !next.done; next = iterator.next()) {
    const entry = next.value;
    if (typeof entry?.[SymbolAsyncDispose] === 'function') await entry[SymbolAsyncDispose]();
  }
}

// The iterator is driven by hand, so that the `finally` can dispose of every
// entry that was not serialized when the consumer stops early. The source of
// the entry being serialized is closed by its `for await` loop.
async function* generateTarArchive(entries) {
  const isAsync = entries[SymbolAsyncIterator] !== undefined;
  const iterator = isAsync ? entries[SymbolAsyncIterator]() : entries[SymbolIterator]();
  let completed = false;
  let current = null;
  try {
    while (true) {
      const next = isAsync ? await iterator.next() : iterator.next();
      if (next.done) break;
      current = next.value;
      const kind = contentKind(current);
      if (kind === CONTENT_DATA) {
        const data = getData(current);
        yield encodeHeader(current, data.length);
        if (data.length > 0) {
          yield data;
          const pad = padding(data.length);
          if (pad.length > 0) yield pad;
        }
      } else if (kind === CONTENT_NONE) {
        yield encodeHeader(current, 0);
      } else {
        const size = checkNumber(current, 'size');
        yield encodeHeader(current, size);
        const entry = current;
        const source = kind === CONTENT_SOURCE ? takeSource(entry) : entry.body;
        current = null;
        let written = 0;
        for await (const chunk of source) {
          checkChunk(entry, chunk, written, size);
          if (chunk.length === 0) continue;
          written += chunk.length;
          yield chunk;
        }
        checkEnd(entry, written, size);
        const pad = padding(size);
        if (pad.length > 0) yield pad;
      }
      current = null;
    }
    yield endOfArchive();
    completed = true;
  } finally {
    if (!completed) {
      if (typeof current?.[SymbolAsyncDispose] === 'function') await current[SymbolAsyncDispose]();
      await disposeQueuedEntries(iterator, isAsync);
    }
  }
}

function* generateTarArchiveSync(entries) {
  const iterator = entries[SymbolIterator]();
  let completed = false;
  let current = null;
  try {
    for (let next = iterator.next(); !next.done; next = iterator.next()) {
      current = next.value;
      const kind = contentKind(current);
      if (kind === CONTENT_DATA) {
        const data = getData(current);
        yield encodeHeader(current, data.length);
        if (data.length > 0) {
          yield data;
          const pad = padding(data.length);
          if (pad.length > 0) yield pad;
        }
      } else if (kind === CONTENT_NONE) {
        yield encodeHeader(current, 0);
      } else {
        if (kind === CONTENT_BODY || !hasSyncSource(current)) {
          throw new ERR_INVALID_STATE(
            `An entry with an asynchronous source cannot be serialized synchronously (${current.path})`);
        }
        const size = checkNumber(current, 'size');
        yield encodeHeader(current, size);
        const entry = current;
        const source = takeSource(entry);
        current = null;
        let written = 0;
        for (const chunk of source) {
          checkChunk(entry, chunk, written, size);
          if (chunk.length === 0) continue;
          written += chunk.length;
          yield chunk;
        }
        checkEnd(entry, written, size);
        const pad = padding(size);
        if (pad.length > 0) yield pad;
      }
      current = null;
    }
    yield endOfArchive();
    completed = true;
  } finally {
    if (!completed) {
      if (typeof current?.[SymbolDispose] === 'function') current[SymbolDispose]();
      for (let next = iterator.next(); !next.done; next = iterator.next()) {
        const entry = next.value;
        if (typeof entry?.[SymbolDispose] === 'function') entry[SymbolDispose]();
      }
    }
  }
}

// One block of the archive as a gzip member. The promise is never rejected:
// a block may fail while nothing awaits it yet.
function compressBlock(block, options) {
  return new Promise((resolve) => {
    lazyZlib().gzip(block, options, (error, data) => resolve({ __proto__: null, error, data }));
  });
}

// Cuts the archive into blocks and compresses them in parallel. The members
// are yielded in order, and at most COMPRESSION_PARALLELISM blocks are in
// flight. The chunks are copied to the block: nothing of the archive is
// referenced after the entries moved on. Leaving the `for await` loop early
// closes `chunks`, which disposes of the entries that were not written.
async function* compressArchive(chunks, level) {
  const options = { __proto__: null, level };
  const pending = [];
  let block = null;
  let filled = 0;
  for await (const chunk of chunks) {
    let offset = 0;
    while (offset < chunk.length) {
      block ??= Buffer.allocUnsafeSlow(COMPRESSION_BLOCK_SIZE);
      const length = MathMin(COMPRESSION_BLOCK_SIZE - filled, chunk.length - offset);
      block.set(chunk.subarray(offset, offset + length), filled);
      filled += length;
      offset += length;
      if (filled < COMPRESSION_BLOCK_SIZE) break;
      ArrayPrototypePush(pending, compressBlock(block, options));
      block = null;
      filled = 0;
      if (pending.length >= COMPRESSION_PARALLELISM) {
        const { error, data } = await ArrayPrototypeShift(pending);
        if (error) throw error;
        yield data;
      }
    }
  }
  if (filled > 0) ArrayPrototypePush(pending, compressBlock(block.subarray(0, filled), options));
  while (pending.length > 0) {
    const { error, data } = await ArrayPrototypeShift(pending);
    if (error) throw error;
    yield data;
  }
}

// The same members as compressArchive(), one at a time. The block is reused:
// it is compressed before the next chunk is copied to it.
function* compressArchiveSync(chunks, level) {
  const { gzipSync } = lazyZlib();
  const options = { __proto__: null, level };
  const block = Buffer.allocUnsafeSlow(COMPRESSION_BLOCK_SIZE);
  let filled = 0;
  for (const chunk of chunks) {
    let offset = 0;
    while (offset < chunk.length) {
      const length = MathMin(COMPRESSION_BLOCK_SIZE - filled, chunk.length - offset);
      block.set(chunk.subarray(offset, offset + length), filled);
      filled += length;
      offset += length;
      if (filled < COMPRESSION_BLOCK_SIZE) break;
      filled = 0;
      yield gzipSync(block, options);
    }
  }
  if (filled > 0) yield gzipSync(block.subarray(0, filled), options);
}

function validateArchiveOptions(options) {
  if (options !== undefined) validateObject(options, 'options');
  const compression = options?.compression;
  const level = options?.level;
  if (compression !== undefined) validateOneOf(compression, 'options.compression', ['gzip']);
  if (level !== undefined) validateInteger(level, 'options.level', -1, 9);
  return { __proto__: null, compression, level };
}

/**
 * Serializes `entries` into a `Readable` stream of the bytes of a tar
 * archive. The archive is not compressed unless `options.compression` is
 * set: it can also be piped through `createGzip()`, for example.
 * @param {Iterable<TarEntry> | AsyncIterable<TarEntry>} entries
 * @param {{ compression?: 'gzip', level?: number }} [options]
 * @returns {import('stream').Readable}
 */
function createTarArchive(entries, options) {
  if (entries == null ||
      (typeof entries[SymbolAsyncIterator] !== 'function' && typeof entries[SymbolIterator] !== 'function')) {
    throw new ERR_INVALID_ARG_TYPE('entries', ['Iterable', 'AsyncIterable'], entries);
  }
  const { compression, level } = validateArchiveOptions(options);
  Readable ??= require('stream').Readable;
  const archive = generateTarArchive(entries);
  return Readable.from(compression === undefined ? archive : compressArchive(archive, level), { objectMode: false });
}

/**
 * The synchronous counterpart of `createTarArchive()`.
 * @param {Iterable<TarEntry>} entries
 * @param {{ compression?: 'gzip', level?: number }} [options]
 * @returns {Iterator<Buffer>}
 */
function createTarArchiveSync(entries, options) {
  if (entries == null || typeof entries[SymbolIterator] !== 'function') {
    throw new ERR_INVALID_ARG_TYPE('entries', 'Iterable', entries);
  }
  const { compression, level } = validateArchiveOptions(options);
  const archive = generateTarArchiveSync(entries);
  return compression === undefined ? archive : compressArchiveSync(archive, level);
}

/**
 * Creates an archive from files on disk. `files` is an iterable of
 * `[sourcePath, entryPath]` pairs.
 * @param {Iterable<[string, string]> | AsyncIterable<[string, string]>} files
 * @param {{ followSymlinks?: boolean, compression?: 'gzip', level?: number }} [options]
 * @returns {import('stream').Readable}
 */
function tarFiles(files, options) {
  if (files == null ||
      (typeof files[SymbolAsyncIterator] !== 'function' && typeof files[SymbolIterator] !== 'function')) {
    throw new ERR_INVALID_ARG_TYPE('files', ['Iterable', 'AsyncIterable'], files);
  }
  if (options !== undefined) validateObject(options, 'options');
  const followSymlinks = options?.followSymlinks ?? true;
  validateBoolean(followSymlinks, 'options.followSymlinks');
  const archiveOptions = validateArchiveOptions(options);
  return createTarArchive(fileEntries(files, followSymlinks), archiveOptions);
}

// The file is read from the descriptor that the fstat was made on: opening
// it again by path would let a symbolic link swapped in after a stat redirect
// the read. O_NOFOLLOW refuses a link when links are not followed, and
// O_NONBLOCK keeps the open from blocking on a FIFO, so that the fstat can
// refuse what is not a regular file.
async function openRegularFile(sourcePath, followSymlinks) {
  const flags = fs.constants.O_RDONLY | (fs.constants.O_NONBLOCK || 0) |
    (followSymlinks ? 0 : (fs.constants.O_NOFOLLOW || 0));
  const handle = await fs.promises.open(sourcePath, flags);
  try {
    const stat = await handle.stat();
    if (!stat.isFile()) {
      throw new ERR_TAR_UNSUPPORTED_FEATURE(`cannot archive ${sourcePath}: not a regular file`);
    }
    return { __proto__: null, handle, stat };
  } catch (err) {
    await handle.close();
    throw err;
  }
}

function fileOptions(stat) {
  return {
    __proto__: null,
    mode: stat.mode & 0o7777,
    mtime: stat.mtime,
    uid: stat.uid,
    gid: stat.gid,
  };
}

// What a file read ahead of its turn becomes: its entry, with the bytes of
// content that it holds in memory, or `null` for a file to stream, which is
// only opened when its turn comes. The header holds the size, so exactly
// that much is read: a file that grows meanwhile is cut there, one that
// shrinks is an error.
async function prepareFile(pair, followSymlinks, window) {
  const sourcePath = pair?.[0];
  const path = pair?.[1];
  validateString(sourcePath, 'sourcePath');
  validateString(path, 'path');
  const stats = await (followSymlinks ? fs.promises.stat(sourcePath) : fs.promises.lstat(sourcePath));
  if (stats.isSymbolicLink()) {
    const target = await fs.promises.readlink(sourcePath);
    return { __proto__: null, entry: TarEntry.createSymlink(path, target, fileOptions(stats)), buffered: 0 };
  }
  if (stats.isDirectory()) {
    const entry = TarEntry.create(StringPrototypeEndsWith(path, '/') ? path : `${path}/`, Buffer.alloc(0),
                                  fileOptions(stats));
    return { __proto__: null, entry, buffered: 0 };
  }
  // No need to open it now. The size is only a hint here: the descriptor
  // tells what the file is.
  if (stats.size > SMALL_FILE_SIZE || window.closed) return null;
  const { handle, stat } = await openRegularFile(sourcePath, followSymlinks);
  try {
    const size = stat.size;
    if (size > SMALL_FILE_SIZE || window.closed) return null;
    const data = Buffer.allocUnsafe(size);
    window.buffered += size;
    let length = 0;
    while (length < size) {
      const { bytesRead } = await handle.read(data, length, size - length, length);
      if (bytesRead === 0) throw invalidEntry({ path }, `content is ${length} bytes, expected ${size}`);
      length += bytesRead;
    }
    return { __proto__: null, entry: TarEntry.create(path, data, fileOptions(stat)), buffered: size };
  } finally {
    await handle.close();
  }
}

// The entry of a file that is streamed from its descriptor. The stream
// closes the handle when it ends or is destroyed.
async function streamFile(pair, followSymlinks) {
  const { handle, stat } = await openRegularFile(pair[0], followSymlinks);
  const options = fileOptions(stat);
  options.size = stat.size;
  let stream;
  try {
    if (stat.size === 0) {
      await handle.close();
      return TarEntry.create(pair[1], Buffer.alloc(0), options);
    }
    stream = fs.createReadStream(undefined, { fd: handle, start: 0, end: stat.size - 1 });
    return TarEntry.createStream(pair[1], stream, options);
  } catch (err) {
    if (stream !== undefined) stream.destroy();
    else await handle.close();
    throw err;
  }
}

// The entries of tarFiles(). Files are prepared ahead of the one that is
// being written, several at a time, and yielded in the order of `files`: a
// window of slots, one for each pair that was pulled. A failure takes the
// slot of its file, the failure of `files` itself the one after the last
// pair, so that an error is thrown when its turn comes, after the entries
// before it. A file to stream is only opened at its turn: the window never
// holds a descriptor longer than it takes to read a small file.
async function* fileEntries(files, followSymlinks) {
  fs ??= require('fs');
  const isAsync = files[SymbolAsyncIterator] !== undefined;
  const iterator = isAsync ? files[SymbolAsyncIterator]() : files[SymbolIterator]();
  const window = { __proto__: null, buffered: 0, closed: false };
  const slots = [];
  // Whether `files` ended or threw: it is not closed then.
  let exhausted = false;
  // The pending next() of an asynchronous `files`. It is never rejected.
  let pulling = null;

  function addSlot(pair, promise) {
    const slot = { __proto__: null, pair, settled: false, failed: false, value: undefined, promise: undefined };
    slot.promise = PromisePrototypeThen(promise, (value) => {
      slot.settled = true;
      slot.value = value;
    }, (error) => {
      slot.settled = true;
      slot.failed = true;
      slot.value = error;
    });
    ArrayPrototypePush(slots, slot);
  }

  function fail(error) {
    exhausted = true;
    const slot = { __proto__: null, pair: undefined, settled: true, failed: true, value: error, promise: undefined };
    ArrayPrototypePush(slots, slot);
  }

  function accept(next) {
    if (window.closed) return;
    try {
      if (next.done) exhausted = true;
      else addSlot(next.value, prepareFile(next.value, followSymlinks, window));
    } catch (err) {
      fail(err);
    }
  }

  // The first file is always pulled: the limits only hold back the others.
  function pull() {
    while (!exhausted && pulling === null && (slots.length === 0 ||
           (slots.length < READ_AHEAD_ENTRIES && window.buffered < READ_AHEAD_BYTES))) {
      try {
        if (isAsync) {
          pulling = PromisePrototypeThen(iterator.next(), (next) => {
            pulling = null;
            accept(next);
          }, (error) => {
            pulling = null;
            if (!window.closed) fail(error);
          });
        } else {
          accept(iterator.next());
        }
      } catch (err) {
        fail(err);
      }
    }
  }

  // Closes `files`. Never rejected: it is awaited after what is in flight.
  async function closeFiles() {
    try {
      await iterator.return();
    } catch (error) {
      return { __proto__: null, error };
    }
    return null;
  }

  let completed = false;
  let failed = false;
  try {
    while (true) {
      pull();
      if (slots.length === 0) {
        if (pulling === null) break;
        await pulling;
        continue;
      }
      const slot = slots[0];
      if (!slot.settled) {
        // An entry is not held back by a slow `files`, nor the other way.
        await (pulling === null ? slot.promise : SafePromiseRace([slot.promise, pulling]));
        continue;
      }
      ArrayPrototypeShift(slots);
      if (slot.failed) throw slot.value;
      if (slot.value !== null) {
        try {
          yield slot.value.entry;
        } finally {
          window.buffered -= slot.value.buffered;
        }
        continue;
      }
      const entry = await streamFile(slot.pair, followSymlinks);
      let handedOff = false;
      try {
        yield entry;
        handedOff = true;
      } finally {
        if (!handedOff) await entry[SymbolAsyncDispose]();
      }
    }
    completed = true;
  } catch (err) {
    failed = true;
    throw err;
  } finally {
    if (!completed) {
      // Nothing more is read ahead, and `files` is told to stop, as a
      // `for await` loop would. What is in flight has to settle: each read
      // closes its own descriptor. The entries that were prepared hold their
      // data, there is nothing to dispose of.
      window.closed = true;
      const closing = !exhausted && typeof iterator.return === 'function' ? closeFiles() : null;
      if (pulling !== null) await pulling;
      for (let i = 0; i < slots.length; i++) {
        if (!slots[i].settled) await slots[i].promise;
      }
      // An error of `files` when it is closed is thrown as `for await` does:
      // unless another one stopped the archive already.
      const closed = await closing;
      // eslint-disable-next-line no-unsafe-finally
      if (closed !== null && !failed) throw closed.error;
    }
  }
}

module.exports = {
  createTarArchive,
  createTarArchiveSync,
  tarFiles,
};
