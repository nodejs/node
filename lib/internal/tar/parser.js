'use strict';

// A push parser for tar streams.
//
// The parser is a plain state machine: it does no I/O and creates no streams.
// Feed it chunks with write(), and it calls back synchronously:
//
//   onentry(entry)       for every entry. Return false to skip its body.
//   ondata(chunk, entry) for each part of the body of a wanted entry.
//                        `chunk` is a view into the written chunk.
//   onentryend(entry)    after the last part of a wanted body.
//
// When no `ondata` callback is given, every body is skipped. A skipped body is
// reported by `skippable`, so that sources that can seek (files) can jump over
// it instead of reading it: see skip().

const {
  NumberIsSafeInteger,
  ObjectAssign,
  StringPrototypeCharCodeAt,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_OUT_OF_RANGE,
    ERR_TAR_INVALID_ARCHIVE,
    ERR_TAR_INVALID_ENTRY,
  },
} = require('internal/errors');
const {
  validateBoolean,
  validateFunction,
  validateInteger,
  validateObject,
} = require('internal/validators');
const { Buffer } = require('buffer');
const { isArrayBufferView } = require('internal/util/types');
const {
  BLOCK_SIZE,
  BLOCK_OK,
  BLOCK_ZERO,
  TYPE_PAX,
  TYPE_PAX_GLOBAL,
  TYPE_GNU_LONG_PATH,
  TYPE_GNU_LONG_LINK,
  TYPE_OLD_PAX,
  HeaderCache,
  decodeHeader,
  readSize,
  readString,
  readTypeflag,
  verifyChecksum,
} = require('internal/tar/header');
const { PaxRecords, applyPax, parsePax } = require('internal/tar/pax');
const { TarEntry } = require('internal/tar/entry');

const S_HEADER = 0;
const S_BODY = 1;
const S_SKIP = 2;
const S_META = 3;
const S_END = 4;

const DEFAULT_MAX_META_SIZE = 1024 * 1024;

function noop() {}

function paddingOf(size) {
  return (BLOCK_SIZE - (size % BLOCK_SIZE)) % BLOCK_SIZE;
}

// The internal parser. Its options are trusted and its chunks must be
// Buffers: see TarParser for the public, validating variant.
class Parser {
  #onentry;
  #ondata;
  #onentryend;
  #onwarn;
  #strict;
  #maxMetaSize;

  #state = S_HEADER;
  // Bytes left in the current body, skipped area or meta entry.
  #remaining = 0;
  // Padding after the current body.
  #padding = 0;
  #entry = null;
  // Absolute position in the archive.
  #position = 0;
  #ended = false;
  #sawZeroBlock = false;

  // A header block split across chunks.
  #block = null;
  #blockLength = 0;
  // Body of a pax or GNU long name entry split across chunks.
  #meta = null;
  #metaLength = 0;
  #metaType = 0;

  #globalPax = null;
  #nextPax = null;
  #longPath = null;
  #longLink = null;
  #cache = new HeaderCache();

  constructor(options) {
    this.#onentry = options.onentry ?? noop;
    this.#ondata = options.ondata ?? null;
    this.#onentryend = options.onentryend ?? noop;
    this.#onwarn = options.onwarn ?? noop;
    this.#strict = options.strict === true;
    this.#maxMetaSize = options.maxMetaSize ?? DEFAULT_MAX_META_SIZE;
  }

  // Bytes that the parser will discard without looking at them.
  get skippable() {
    return this.#state === S_SKIP ? this.#remaining : 0;
  }

  // True when the archive end marker has been seen.
  get done() {
    return this.#state === S_END;
  }

  // Tells the parser that the source jumped over `n` skippable bytes.
  skip(n) {
    this.#remaining -= n;
    this.#position += n;
    if (this.#remaining === 0) {
      this.#state = S_HEADER;
    }
  }

  // Skips the rest of the body being delivered: no more ondata() nor
  // onentryend() for it. Returns false when no body is being delivered.
  skipBody() {
    if (this.#state !== S_BODY) return false;
    this.#entry = null;
    this.#remaining += this.#padding;
    this.#state = S_SKIP;
    return true;
  }

  write(chunk) {
    const len = chunk.length;
    let pos = 0;
    while (pos < len) {
      switch (this.#state) {
        case S_HEADER: {
          const have = this.#blockLength;
          if (have === 0 && len - pos >= BLOCK_SIZE) {
            this.#header(chunk, pos);
            pos += BLOCK_SIZE;
            break;
          }
          // Copied: the source may reuse its buffer.
          const block = this.#block ??= Buffer.allocUnsafeSlow(BLOCK_SIZE);
          const need = BLOCK_SIZE - have;
          if (len - pos < need) {
            chunk.copy(block, have, pos, len);
            this.#blockLength = have + len - pos;
            pos = len;
          } else {
            chunk.copy(block, have, pos, pos + need);
            pos += need;
            this.#blockLength = 0;
            this.#header(block, 0);
          }
          break;
        }
        case S_BODY: {
          const avail = len - pos;
          const remaining = this.#remaining;
          if (avail >= remaining) {
            const end = pos + remaining;
            this.#position += remaining;
            this.#remaining = 0;
            this.#ondata(pos === 0 && end === len ? chunk : chunk.subarray(pos, end), this.#entry);
            pos = end;
            // The callback may have called skipBody().
            if (this.#state === S_BODY) this.#endBody();
          } else {
            this.#remaining = remaining - avail;
            this.#position += avail;
            this.#ondata(pos === 0 ? chunk : chunk.subarray(pos), this.#entry);
            pos = len;
          }
          break;
        }
        case S_SKIP: {
          const avail = len - pos;
          const remaining = this.#remaining;
          if (avail >= remaining) {
            pos += remaining;
            this.#position += remaining;
            this.#remaining = 0;
            this.#state = S_HEADER;
          } else {
            this.#remaining = remaining - avail;
            this.#position += avail;
            pos = len;
          }
          break;
        }
        case S_META: {
          const avail = len - pos;
          const remaining = this.#remaining;
          if (avail >= remaining) {
            const end = pos + remaining;
            let data;
            if (this.#meta === null) {
              data = chunk.subarray(pos, end);
            } else {
              data = this.#meta;
              chunk.copy(data, this.#metaLength, pos, end);
              this.#meta = null;
              this.#metaLength = 0;
            }
            pos = end;
            this.#position += remaining;
            this.#remaining = 0;
            this.#endMeta(data);
          } else {
            // Copied: the source may reuse its buffer. The size was checked
            // against maxMetaSize.
            this.#meta ??= Buffer.allocUnsafeSlow(remaining);
            chunk.copy(this.#meta, this.#metaLength, pos, len);
            this.#metaLength += avail;
            this.#remaining = remaining - avail;
            this.#position += avail;
            pos = len;
          }
          break;
        }
        default:
          // After the end marker: ignore trailing data (usually zeros).
          this.#position += len - pos;
          pos = len;
      }
    }
  }

  end() {
    if (this.#ended) return;
    this.#ended = true;
    // Drop the references to the last buffers seen.
    this.#cache = new HeaderCache();
    this.#block = null;
    this.#meta = null;
    if (this.#state === S_END) return;
    if (this.#state === S_HEADER && this.#blockLength === 0) {
      // EOF on a block boundary without the end marker: accepted.
      if (this.#nextPax !== null || this.#longPath !== null || this.#longLink !== null) {
        throw new ERR_TAR_INVALID_ARCHIVE('unexpected end of archive after an extended header');
      }
      this.#state = S_END;
      return;
    }
    // Trailing padding of the last entry missing: tolerated.
    if (this.#state === S_SKIP && this.#entry === null && this.#remaining <= this.#padding) {
      this.#state = S_END;
      return;
    }
    throw truncatedArchive(this.#position, this.#entry?.path);
  }

  #warn(message, position, path) {
    const err = new ERR_TAR_INVALID_ENTRY(message);
    err.position = position;
    if (path !== undefined) err.path = path;
    if (this.#strict) {
      throw err;
    }
    this.#onwarn(err);
  }

  #header(buf, off) {
    const offset = this.#position;
    this.#position += BLOCK_SIZE;
    const check = verifyChecksum(buf, off, this.#cache);
    if (check !== BLOCK_OK) {
      if (check === BLOCK_ZERO) {
        if (this.#sawZeroBlock) {
          this.#state = S_END;
        } else {
          this.#sawZeroBlock = true;
        }
        return;
      }
      this.#warn('invalid header checksum', offset);
      return;
    }
    this.#sawZeroBlock = false;

    const flag = readTypeflag(buf, off);
    if (flag === TYPE_PAX || flag === TYPE_PAX_GLOBAL || flag === TYPE_GNU_LONG_PATH ||
        flag === TYPE_GNU_LONG_LINK || flag === TYPE_OLD_PAX) {
      this.#startMeta(buf, off, flag, offset);
      return;
    }

    const entry = new TarEntry();
    const slash = decodeHeader(buf, off, entry, this.#cache);
    entry.offset = offset;
    const globalPax = this.#globalPax;
    const nextPax = this.#nextPax;
    if (globalPax !== null) {
      applyPax(entry, globalPax, true);
    }
    if (nextPax !== null) {
      applyPax(entry, nextPax, false);
      entry.pax = globalPax !== null ? ObjectAssign(new PaxRecords(), globalPax, nextPax) : nextPax;
    } else if (globalPax !== null) {
      entry.pax = globalPax;
    }
    // A GNU long name that is still there came after the pax path.
    if (this.#longPath !== null) {
      entry.path = this.#longPath;
    }
    if (this.#longLink !== null) {
      entry.linkpath = this.#longLink;
    }

    // Where tools disagree on what an entry is, they disagree on where the
    // next one starts, or on its name: an archive then shows different files
    // to different tools. What follows is what node-tar does.
    //
    // An entry that is dropped has no body: the next block is read as a
    // header. Its extended headers stay pending, for the next entry.
    if (!NumberIsSafeInteger(entry.size)) {
      this.#warn('invalid entry size', offset, entry.path);
      return;
    }
    const path = entry.path;
    if (path === '') {
      this.#warn('path is required', offset);
      return;
    }
    // Archives without a directory type mark directories with a slash, at
    // the end of the name in the header or of the path that replaces it.
    if (entry.type === 'File') {
      const replaced = this.#longPath !== null || (nextPax !== null && nextPax.path !== undefined);
      if (replaced ? StringPrototypeCharCodeAt(path, path.length - 1) === 0x2f : slash) {
        entry.type = 'Directory';
      }
    }
    const isLink = entry.type === 'Link' || entry.type === 'SymbolicLink';
    if (isLink && entry.linkpath === '') {
      this.#warn('linkpath required', offset, path);
      return;
    }
    if (!isLink && entry.linkpath !== '') {
      this.#warn('linkpath forbidden', offset, path);
      return;
    }
    // The link path of a global header is not part of the checks above. It
    // replaces the one of the header, but not one from an extended header.
    if (globalPax !== null && globalPax.linkpath && this.#longLink === null &&
        !(nextPax !== null && nextPax.linkpath)) {
      entry.linkpath = globalPax.linkpath;
    }
    // The size of a directory is not the size of a body: some tools write
    // the size that stat() reports.
    if (entry.type === 'Directory') {
      entry.size = 0;
    }
    this.#nextPax = null;
    this.#longPath = null;
    this.#longLink = null;

    const size = entry.size;
    const padding = paddingOf(size);

    if (this.#onentry(entry) === false || this.#ondata === null) {
      this.#entry = null;
      this.#remaining = size + padding;
      this.#padding = padding;
      this.#state = this.#remaining > 0 ? S_SKIP : S_HEADER;
      return;
    }

    this.#entry = entry;
    this.#padding = padding;
    if (size === 0) {
      this.#endBody();
    } else {
      this.#remaining = size;
      this.#state = S_BODY;
    }
  }

  #endBody() {
    const entry = this.#entry;
    this.#entry = null;
    this.#afterBody();
    this.#onentryend(entry);
  }

  #afterBody() {
    if (this.#padding > 0) {
      this.#remaining = this.#padding;
      this.#state = S_SKIP;
    } else {
      this.#state = S_HEADER;
    }
  }

  #startMeta(buf, off, flag, offset) {
    const size = readSize(buf, off);
    const padding = paddingOf(size);
    this.#entry = null;
    if (size > this.#maxMetaSize || size < 0 || !NumberIsSafeInteger(size)) {
      if (size < 0 || !NumberIsSafeInteger(size)) {
        this.#warn('invalid extended header size', offset);
        return;
      }
      this.#padding = padding;
      this.#remaining = size + padding;
      this.#state = this.#remaining > 0 ? S_SKIP : S_HEADER;
      this.#warn('extended header too large', offset);
      return;
    }
    this.#padding = padding;
    this.#metaType = flag;
    if (size === 0) {
      this.#endMeta(Buffer.alloc(0));
      return;
    }
    this.#remaining = size;
    this.#state = S_META;
  }

  #endMeta(data) {
    switch (this.#metaType) {
      case TYPE_PAX:
      case TYPE_OLD_PAX: {
        // Of a pax path and a GNU long name, the last one wins.
        const records = parsePax(data);
        if (records.path !== undefined) this.#longPath = null;
        if (records.linkpath !== undefined) this.#longLink = null;
        this.#nextPax = this.#nextPax !== null ? ObjectAssign(this.#nextPax, records) : records;
        break;
      }
      case TYPE_PAX_GLOBAL:
        // Later global headers add to (and override) earlier ones.
        this.#globalPax = parsePax(
          data,
          this.#globalPax !== null ? ObjectAssign(new PaxRecords(), this.#globalPax) : new PaxRecords());
        break;
      case TYPE_GNU_LONG_PATH:
        this.#longPath = readString(data, 0, data.length);
        break;
      case TYPE_GNU_LONG_LINK:
        this.#longLink = readString(data, 0, data.length);
        break;
    }
    this.#afterBody();
  }
}

function truncatedArchive(position, path) {
  const err = new ERR_TAR_INVALID_ARCHIVE('unexpected end of archive');
  err.position = position;
  if (path !== undefined) err.path = path;
  return err;
}

function validateParserOptions(options) {
  const { onentry, ondata, onentryend, onwarn, strict, maxMetaSize } = options;
  if (onentry !== undefined) validateFunction(onentry, 'options.onentry');
  if (ondata !== undefined) validateFunction(ondata, 'options.ondata');
  if (onentryend !== undefined) validateFunction(onentryend, 'options.onentryend');
  if (onwarn !== undefined) validateFunction(onwarn, 'options.onwarn');
  if (strict !== undefined) validateBoolean(strict, 'options.strict');
  if (maxMetaSize !== undefined) validateInteger(maxMetaSize, 'options.maxMetaSize', 0);
}

// The public parser: validates its options and its input.
class TarParser extends Parser {
  constructor(options = { __proto__: null }) {
    validateObject(options, 'options');
    validateParserOptions(options);
    super(options);
  }

  skip(n) {
    validateInteger(n, 'n', 0);
    if (n > this.skippable) {
      throw new ERR_OUT_OF_RANGE('n', `<= ${this.skippable}`, n);
    }
    super.skip(n);
  }

  write(chunk) {
    if (!isArrayBufferView(chunk)) {
      throw new ERR_INVALID_ARG_TYPE('chunk', ['Buffer', 'TypedArray', 'DataView'], chunk);
    }
    if (!Buffer.isBuffer(chunk)) {
      chunk = Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
    }
    super.write(chunk);
  }
}

module.exports = {
  Parser,
  TarParser,
  truncatedArchive,
  validateParserOptions,
};
