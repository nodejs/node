'use strict';

// `TarEntry`: what the parser hands out for each entry of an archive it
// reads, and what `createTarArchive()` serializes. An entry made by one of
// the static factories carries its content: a buffer, or a source that is
// drained when the entry is serialized.

const {
  Date,
  DatePrototypeGetTime,
  NumberIsNaN,
  NumberMAX_SAFE_INTEGER,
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
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');
const {
  validateInteger,
  validateObject,
  validateString,
} = require('internal/validators');
const { kEmptyObject } = require('internal/util');
const { isAnyArrayBuffer, isArrayBufferView, isDate } = require('internal/util/types');
const { Buffer } = require('buffer');

// Accessors for the content of an entry, for the serializer.
let getData;
let hasSource;
let hasSyncSource;
let isTarEntry;
let takeSource;

function validatePath(path, name) {
  validateString(path, name);
  if (path === '' || StringPrototypeIncludes(path, '\0')) {
    throw new ERR_INVALID_ARG_VALUE(name, path, 'must be a non-empty string without null bytes');
  }
}

// Applies the metadata options that every factory takes.
function applyOptions(entry, options, defaultMode) {
  validateObject(options, 'options');
  const { mode = defaultMode, mtime, uid = 0, gid = 0, uname = '', gname = '' } = options;
  validateInteger(mode, 'options.mode', 0, 0o7777);
  validateInteger(uid, 'options.uid', 0, NumberMAX_SAFE_INTEGER);
  validateInteger(gid, 'options.gid', 0, NumberMAX_SAFE_INTEGER);
  validateString(uname, 'options.uname');
  validateString(gname, 'options.gname');
  if (mtime !== undefined) {
    if (!isDate(mtime)) {
      throw new ERR_INVALID_ARG_TYPE('options.mtime', 'Date', mtime);
    }
    if (NumberIsNaN(DatePrototypeGetTime(mtime))) {
      throw new ERR_INVALID_ARG_VALUE('options.mtime', mtime);
    }
  }
  entry.mode = mode;
  entry.uid = uid;
  entry.gid = gid;
  entry.uname = uname;
  entry.gname = gname;
  entry.mtime = mtime ?? new Date();
}

class TarEntry {
  #data = null;
  #source = null;

  static {
    getData = (entry) => entry.#data;
    hasSource = (entry) => entry.#source !== null;
    hasSyncSource = (entry) => typeof entry.#source?.[SymbolIterator] === 'function';
    isTarEntry = (value) => value !== null && typeof value === 'object' && #source in value;
    takeSource = (entry) => {
      const source = entry.#source;
      entry.#source = null;
      return source;
    };
  }

  constructor() {
    this.path = '';
    this.type = 'File';
    this.size = 0;
    this.mode = 0;
    this.uid = 0;
    this.gid = 0;
    this.mtime = null;
    this.atime = null;
    this.ctime = null;
    this.linkpath = '';
    this.uname = '';
    this.gname = '';
    this.devmajor = 0;
    this.devminor = 0;
    this.pax = null;
    // Offset of the header block in the archive.
    this.offset = 0;
    // The body reader, with tarEntries().
    this.body = null;
  }

  // A file with `data` as its content, or a directory when `path` ends with
  // a slash. The entry keeps a view of `data`, not a copy.
  static create(path, data, options = kEmptyObject) {
    validatePath(path, 'path');
    let content;
    if (isArrayBufferView(data)) {
      content = Buffer.from(data.buffer, data.byteOffset, data.byteLength);
    } else if (isAnyArrayBuffer(data)) {
      content = Buffer.from(data);
    } else {
      throw new ERR_INVALID_ARG_TYPE('data', ['Buffer', 'TypedArray', 'DataView', 'ArrayBuffer'], data);
    }
    const isDirectory = StringPrototypeEndsWith(path, '/');
    if (isDirectory && content.length > 0) {
      throw new ERR_INVALID_ARG_VALUE('data', data, 'must be empty for a directory entry');
    }
    const entry = new TarEntry();
    applyOptions(entry, options, isDirectory ? 0o755 : 0o644);
    entry.path = path;
    if (isDirectory) {
      entry.type = 'Directory';
    } else {
      entry.size = content.length;
      entry.#data = content;
    }
    return entry;
  }

  // A file whose content is drained from `source` when the entry is
  // serialized. A tar header comes before the content and holds its size, so
  // the size must be known up front.
  static createStream(path, source, options) {
    validatePath(path, 'path');
    if (StringPrototypeEndsWith(path, '/')) {
      throw new ERR_INVALID_ARG_VALUE('path', path, 'a directory entry cannot be streamed');
    }
    if (source == null ||
        (typeof source[SymbolAsyncIterator] !== 'function' && typeof source[SymbolIterator] !== 'function')) {
      throw new ERR_INVALID_ARG_TYPE('source', ['AsyncIterable', 'Iterable'], source);
    }
    validateObject(options, 'options');
    validateInteger(options.size, 'options.size', 0, NumberMAX_SAFE_INTEGER);
    const entry = new TarEntry();
    applyOptions(entry, options, 0o644);
    entry.path = path;
    entry.size = options.size;
    entry.#source = source;
    return entry;
  }

  static createSymlink(path, target, options = kEmptyObject) {
    return TarEntry.#createLink('SymbolicLink', path, target, options, 0o777);
  }

  // A hard link to `target`, the path of an earlier entry of the archive.
  static createLink(path, target, options = kEmptyObject) {
    return TarEntry.#createLink('Link', path, target, options, 0o644);
  }

  static #createLink(type, path, target, options, defaultMode) {
    validatePath(path, 'path');
    validatePath(target, 'target');
    const entry = new TarEntry();
    applyOptions(entry, options, defaultMode);
    entry.path = path;
    entry.type = type;
    entry.linkpath = target;
    return entry;
  }

  // Releases the source of a streaming entry that was never serialized. An
  // entry given to an archive is disposed of by the archive.
  [SymbolDispose]() {
    const source = this.#source;
    this.#source = null;
    if (source === null) return;
    if (typeof source.destroy === 'function') source.destroy();
    else if (typeof source.return === 'function') source.return();
  }

  async [SymbolAsyncDispose]() {
    const source = this.#source;
    this.#source = null;
    if (source === null) return;
    if (typeof source[SymbolAsyncDispose] === 'function') await source[SymbolAsyncDispose]();
    else if (typeof source.destroy === 'function') source.destroy();
    else if (typeof source.return === 'function') await source.return();
  }
}

module.exports = {
  TarEntry,
  getData,
  hasSource,
  hasSyncSource,
  isTarEntry,
  takeSource,
};
