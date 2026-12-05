'use strict';

// Feeding archive bytes into a Parser, from files, buffers, streams and
// iterables, with transparent decompression.
//
// Uncompressed files are read with positional reads. When the parser is
// skipping a body (because nobody wants it), the reader jumps over it instead
// of reading it.
//
// Decompression is done with SyncDecompressor, also by the async readers: it
// is several times faster than zlib streams. The async readers feed it in
// slices and yield to the event loop regularly.
//
// Options of the feeders:
//  - compression: true/'gzip'/'zstd'/'brotli' to force, false to disable,
//    undefined to detect;
//  - file: the name of the archive, to detect brotli;
//  - seek: jump over skipped bodies (files only);
//  - reuse: chunks are not retained by the consumer, so read buffers can be
//    reused right away;
//  - pool: a BufferPool for the read buffers, when chunks are retained;
//  - wait(): returns a promise when the consumer needs the reader to slow
//    down, or null;
//  - ondetect(kind): called with the compression found in a file, before
//    anything is parsed.

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  MathFloor,
  MathMax,
  MathMin,
  Promise,
  PromisePrototypeThen,
  SymbolAsyncIterator,
  SymbolIterator,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_TAR_INVALID_ARCHIVE,
  },
} = require('internal/errors');
const { Buffer } = require('buffer');
const fs = require('fs');
const { setImmediate } = require('timers');
const { isAnyArrayBuffer, isArrayBufferView } = require('internal/util/types');
const {
  DETECT_LENGTH,
  SyncDecompressor,
  resolveCompression,
} = require('internal/tar/decompress');
const { truncatedArchive } = require('internal/tar/parser');

// Reads after a seek start this small (often only a header is needed)...
const MIN_CHUNK = 4 * 1024;
// ...but the first one is larger: small archives are then read at once.
const FIRST_CHUNK = 64 * 1024;
// ...and once they have grown back to this size, the async readers read the
// next chunk while the current one is parsed.
const AHEAD_MIN = 64 * 1024;
// ...and seeks are only worth it over this many bytes.
const SEEK_MIN = 128 * 1024;
const MAX_CHUNK = 1024 * 1024;
// Compressed input is fed to the decompressor in slices, sized from the
// compression ratio so that each makes about SLICE_OUTPUT bytes (an archive
// can compress a thousand times)...
const INPUT_SLICE = 64 * 1024;
const MAX_INPUT_SLICE = 1024 * 1024;
const SLICE_OUTPUT = 4 * 1024 * 1024;
// ...yielding to the event loop after this much output.
const YIELD_EVERY = 8 * 1024 * 1024;

function noop() {}

// Blobs are rarely the source of an archive: their module is not loaded with
// `node:zlib`.
let isBlob;
function lazyIsBlob(value) {
  isBlob ??= require('internal/blob').isBlob;
  return isBlob(value);
}

// Read buffers kept for the next calls, for the readers whose chunks are not
// retained (the async ones use two at a time).
const spares = [];
const MAX_SPARES = 2;

function takeBuffer() {
  return ArrayPrototypePop(spares) ?? Buffer.allocUnsafeSlow(MAX_CHUNK);
}

function giveBack(buf) {
  if (spares.length < MAX_SPARES) ArrayPrototypePush(spares, buf);
}

function toBuffer(chunk) {
  if (Buffer.isBuffer(chunk)) return chunk;
  if (isArrayBufferView(chunk)) return Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
  if (isAnyArrayBuffer(chunk)) return Buffer.from(chunk);
  throw new ERR_INVALID_ARG_TYPE('chunk', ['Buffer', 'TypedArray', 'DataView', 'ArrayBuffer'], chunk);
}

function isBufferSource(input) {
  return isArrayBufferView(input) || isAnyArrayBuffer(input);
}

// A decompressor that writes into `parser`, until the end of the archive.
function decompressorFor(kind, parser, reuse, pool) {
  return new SyncDecompressor(kind, (chunk) => {
    if (!parser.done) parser.write(chunk);
  }, reuse, pool);
}

function nextTurn() {
  return new Promise((resolve) => setImmediate(resolve));
}

// Detects the compression from the first bytes, then feeds the parser,
// directly or through a decompressor.
class Sink {
  constructor(parser, opts) {
    this.parser = parser;
    this.opts = opts;
    this.head = null;
    this.decided = false;
    this.dec = null;
    this.lastYield = 0;
  }

  write(chunk) {
    if (!this.decided) {
      this.head = this.head === null ? chunk : Buffer.concat([this.head, chunk]);
      if (this.head.length < DETECT_LENGTH) return;
      chunk = this.head;
      this.head = null;
      this.#decide(chunk);
    }
    if (this.dec === null) {
      this.parser.write(chunk);
      return;
    }
    for (let off = 0; off < chunk.length; off += INPUT_SLICE) {
      this.dec.write(chunk.length <= INPUT_SLICE ? chunk : chunk.subarray(off, off + INPUT_SLICE));
      if (this.parser.done) return;
    }
  }

  #decide(head) {
    this.decided = true;
    const opts = this.opts;
    const kind = resolveCompression(opts.compression, head, opts.file);
    if (kind !== null) {
      this.dec = decompressorFor(kind, this.parser, opts.reuse === true, opts.pool);
    }
  }

  // A promise when the reader should wait before the next chunk, or null.
  pause() {
    const wait = this.opts.wait;
    if (wait !== undefined) {
      const p = wait();
      if (p !== null) return p;
    }
    if (this.dec !== null && this.dec.produced - this.lastYield > YIELD_EVERY) {
      this.lastYield = this.dec.produced;
      return nextTurn();
    }
    return null;
  }

  end() {
    try {
      if (!this.decided && this.head !== null) {
        const head = this.head;
        this.head = null;
        this.#decide(head);
        this.write(head);
      }
      if (this.dec !== null && !this.parser.done) this.dec.end();
    } finally {
      this.close();
    }
    this.parser.end();
  }

  close() {
    if (this.dec !== null) this.dec.close();
  }
}

// ---------------------------------------------------------------------------
// Sync

// Feeds a whole file into `parser`. The parser (and its consumers) must not
// retain the chunks: the read buffer is reused.
function feedFileSync(file, parser, opts) {
  const fd = fs.openSync(file, 'r');
  try {
    feedFdSync(fd, parser, opts);
  } finally {
    fs.closeSync(fd);
  }
}

function feedFdSync(fd, parser, opts) {
  const seek = opts.seek === true;
  const buf = takeBuffer();
  const chunkSize = buf.length;
  try {
    let len = seek ? FIRST_CHUNK : chunkSize;
    let n = fs.readSync(fd, buf, 0, len, 0);
    let pos = n;
    const kind = resolveCompression(opts.compression, buf.subarray(0, MathMin(n, DETECT_LENGTH)), opts.file);

    if (kind !== null) {
      const dec = decompressorFor(kind, parser, true);
      try {
        while (n > 0) {
          dec.write(buf.subarray(0, n));
          if (parser.done) break;
          n = fs.readSync(fd, buf, 0, chunkSize, pos);
          pos += n;
        }
        if (!parser.done) dec.end();
      } finally {
        dec.close();
      }
      parser.end();
      return;
    }

    // Skips are blind; the file size is only checked at the end.
    let skipped = false;
    while (n > 0) {
      parser.write(n === chunkSize ? buf : buf.subarray(0, n));
      if (parser.done) break;
      skipped = false;
      if (seek) {
        const skip = parser.skippable;
        if (skip >= SEEK_MIN) {
          parser.skip(skip);
          pos += skip;
          skipped = true;
          len = MIN_CHUNK;
        } else if (len < chunkSize) {
          len *= 2;
        }
      }
      n = fs.readSync(fd, buf, 0, len, pos);
      pos += n;
    }
    if (skipped && fs.fstatSync(fd).size < pos) throw truncatedArchive(pos);
    parser.end();
  } finally {
    giveBack(buf);
  }
}

// Feeds a Buffer/TypedArray/ArrayBuffer, or an iterable of them.
function feedInputSync(input, parser, opts) {
  if (isBufferSource(input)) {
    input = toBuffer(input);
    const kind = resolveCompression(opts.compression, input.subarray(0, DETECT_LENGTH), opts.file);
    if (kind !== null) {
      const dec = decompressorFor(kind, parser, true);
      try {
        dec.write(input);
        if (!parser.done) dec.end();
      } finally {
        dec.close();
      }
    } else {
      parser.write(input);
    }
    parser.end();
    return;
  }
  if (input == null || typeof input[SymbolIterator] !== 'function') {
    throw new ERR_INVALID_ARG_TYPE(
      'source', ['string', 'URL', 'Buffer', 'TypedArray', 'DataView', 'ArrayBuffer', 'Iterable'], input);
  }
  const sink = new Sink(parser, { __proto__: null, compression: opts.compression, file: opts.file, reuse: true });
  try {
    for (const chunk of input) {
      sink.write(toBuffer(chunk));
      if (parser.done) break;
    }
    sink.end();
  } finally {
    sink.close();
  }
}

// ---------------------------------------------------------------------------
// Async

function read(fd, buf, length, position) {
  return new Promise((resolve, reject) => {
    fs.read(fd, buf, 0, length, position, (err, n) => {
      if (err) reject(err);
      else resolve(n);
    });
  });
}

// A read whose result is the byte count or the error, never rejected: a read
// ahead may end up not being awaited before something throws.
function readAhead(fd, buf, length, position) {
  return new Promise((resolve) => {
    fs.read(fd, buf, 0, length, position, (err, n) => resolve(err ?? n));
  });
}

function openFile(file) {
  return new Promise((resolve, reject) => {
    fs.open(file, 'r', (err, fd) => {
      if (err) reject(err);
      else resolve(fd);
    });
  });
}

function closeFile(fd) {
  return new Promise((resolve) => fs.close(fd, () => resolve()));
}

function fstat(fd) {
  return new Promise((resolve, reject) => {
    fs.fstat(fd, (err, st) => {
      if (err) reject(err);
      else resolve(st);
    });
  });
}

async function feedFile(file, parser, opts) {
  const fd = await openFile(file);
  try {
    await feedFd(fd, parser, opts);
  } finally {
    // Read-only: nothing to wait for.
    fs.close(fd, noop);
  }
}

// Reads an open file into `parser`.
async function feedFd(fd, parser, opts) {
  const reuse = opts.reuse === true;
  const pool = reuse ? null : (opts.pool ?? null);
  const chunkSize = pool !== null ? pool.size : MAX_CHUNK;
  const wait = opts.wait;
  const seek = opts.seek === true;

  function take() {
    if (reuse) return takeBuffer();
    return pool !== null ? pool.get() : Buffer.allocUnsafeSlow(chunkSize);
  }

  function release(b) {
    if (reuse) giveBack(b);
    else if (pool !== null) pool.release(b);
  }

  let len = seek ? MathMin(FIRST_CHUNK, chunkSize) : chunkSize;
  let buf = take();
  let n;
  let kind;
  try {
    n = await read(fd, buf, len, 0);
    kind = resolveCompression(opts.compression, buf.subarray(0, MathMin(n, DETECT_LENGTH)), opts.file);
    if (opts.ondetect !== undefined) opts.ondetect(kind);
  } catch (err) {
    release(buf);
    throw err;
  }
  let pos = n;

  if (kind !== null) {
    // The decompressor is done with a chunk when it asks for the next one:
    // two buffers take turns, the next chunk being read while the current one
    // is decompressed.
    // A short read is the end of a file: nothing is read ahead then (it would
    // only find the end), but what follows is still read if asked for (pipes
    // have short reads too).
    let other = take();
    let ahead = n === len ? readAhead(fd, other, chunkSize, pos) : null;
    let first = buf.subarray(0, n);
    try {
      await feedCompressed(kind, async () => {
        if (first !== null) {
          const f = first;
          first = null;
          return f.length === 0 ? null : f;
        }
        let r;
        if (ahead !== null) {
          r = await ahead;
          ahead = null;
          if (typeof r !== 'number') throw r;
        } else {
          r = await read(fd, other, chunkSize, pos);
        }
        if (r === 0) return null;
        pos += r;
        const cur = other;
        other = buf;
        buf = cur;
        if (r === chunkSize) ahead = readAhead(fd, other, chunkSize, pos);
        return cur.subarray(0, r);
      }, parser, opts);
    } finally {
      if (ahead !== null) await ahead;
      release(buf);
      release(other);
    }
    return;
  }

  let skipped = false;
  // Whether the current chunk followed another one: reads are only made ahead
  // then, not right after opening or seeking (an archive of large files is
  // about to seek again).
  let sequential = false;
  for (;;) {
    if (n === 0) {
      release(buf);
      break;
    }
    // Sequential reads: the next chunk is read while this one is parsed. If
    // the parser then skips past it, it is dropped.
    const nextLen = seek && len < chunkSize ? len * 2 : len;
    let aheadBuf = null;
    let ahead = null;
    if (nextLen >= AHEAD_MIN && n === len && sequential) {
      aheadBuf = take();
      ahead = readAhead(fd, aheadBuf, nextLen, pos);
    }
    try {
      try {
        parser.write(n === buf.length ? buf : buf.subarray(0, n));
      } finally {
        if (!reuse) release(buf);
      }
      if (!parser.done && wait !== undefined) {
        const p = wait();
        if (p !== null) await p;
      }
    } catch (err) {
      if (reuse) release(buf);
      if (ahead !== null) {
        await ahead;
        release(aheadBuf);
      }
      throw err;
    }
    if (parser.done) {
      if (reuse) release(buf);
      if (ahead !== null) {
        await ahead;
        release(aheadBuf);
      }
      break;
    }
    skipped = false;
    const skip = seek ? parser.skippable : 0;
    if (ahead !== null) {
      const r = await ahead;
      if (typeof r !== 'number') {
        if (reuse) release(buf);
        release(aheadBuf);
        throw r;
      }
      if (skip < SEEK_MIN || skip < r) {
        // The parser goes on into the chunk read ahead.
        if (reuse) release(buf);
        buf = aheadBuf;
        n = r;
        pos += r;
        len = nextLen;
        sequential = true;
        continue;
      }
      // All of it is to be skipped: the buffer is used for the next read.
      if (reuse) release(buf);
      buf = aheadBuf;
    } else if (!reuse) {
      buf = take();
    }
    if (skip >= SEEK_MIN) {
      parser.skip(skip);
      pos += skip;
      skipped = true;
      sequential = false;
      len = MIN_CHUNK;
    } else {
      sequential = true;
      len = nextLen;
    }
    try {
      n = await read(fd, buf, len, pos);
    } catch (err) {
      release(buf);
      throw err;
    }
    pos += n;
  }
  if (skipped && (await fstat(fd)).size < pos) throw truncatedArchive(pos);
  parser.end();
}

// Decompresses chunks returned by `next()` (null at the end) into the parser,
// in slices, yielding to the event loop now and then.
async function feedCompressed(kind, next, parser, opts) {
  const wait = opts.wait;
  const dec = decompressorFor(kind, parser, opts.reuse === true, opts.pool);
  let lastYield = 0;
  let slice = INPUT_SLICE;
  try {
    for (;;) {
      const chunk = await next();
      if (chunk === null) break;
      for (let off = 0; off < chunk.length;) {
        const end = MathMin(off + slice, chunk.length);
        const before = dec.produced;
        dec.write(off === 0 && end === chunk.length ? chunk : chunk.subarray(off, end));
        const made = dec.produced - before;
        slice = made <= 0 ?
          INPUT_SLICE :
          MathMax(INPUT_SLICE, MathMin(MAX_INPUT_SLICE, MathFloor(SLICE_OUTPUT * (end - off) / made)));
        off = end;
        if (parser.done) break;
        if (wait !== undefined) {
          const p = wait();
          if (p !== null) await p;
        }
        if (dec.produced - lastYield > YIELD_EVERY) {
          lastYield = dec.produced;
          await nextTurn();
        }
      }
      if (parser.done) break;
    }
    if (!parser.done) dec.end();
  } finally {
    dec.close();
  }
  parser.end();
}

// Feeds a buffer, a Blob, a Node.js Readable, a web ReadableStream, or an
// async or sync iterable of chunks.
async function feedInput(input, parser, opts) {
  if (isBufferSource(input)) {
    const buf = toBuffer(input);
    const kind = resolveCompression(opts.compression, buf.subarray(0, DETECT_LENGTH), opts.file);
    if (kind === null) {
      parser.write(buf);
      parser.end();
      return;
    }
    let done = false;
    await feedCompressed(kind, async () => {
      if (done) return null;
      done = true;
      return buf;
    }, parser, opts);
    return;
  }

  if (lazyIsBlob(input)) {
    input = input.stream();
  }
  if (input == null ||
      (typeof input[SymbolAsyncIterator] !== 'function' && typeof input[SymbolIterator] !== 'function')) {
    throw new ERR_INVALID_ARG_TYPE(
      'source',
      ['string', 'URL', 'Buffer', 'TypedArray', 'DataView', 'ArrayBuffer', 'Blob', 'ReadableStream',
       'stream.Readable', 'Iterable', 'AsyncIterable'],
      input);
  }
  if (typeof input.on === 'function' && typeof input.pause === 'function') {
    await feedReadable(input, parser, opts);
    return;
  }

  const iterator = typeof input[SymbolAsyncIterator] === 'function' ?
    input[SymbolAsyncIterator]() : input[SymbolIterator]();
  const sink = new Sink(parser, opts);
  let finished = false;
  try {
    for (;;) {
      const { value, done } = await iterator.next();
      if (done) {
        finished = true;
        break;
      }
      sink.write(toBuffer(value));
      if (parser.done) break;
      const p = sink.pause();
      if (p !== null) await p;
    }
    sink.end();
  } finally {
    sink.close();
    if (!finished && typeof iterator.return === 'function') await iterator.return();
  }
}

// Feeds a Node.js readable stream, with 'data' events (faster than async
// iteration) and pause()/resume() for backpressure.
function feedReadable(stream, parser, opts) {
  return new Promise((resolve, reject) => {
    const sink = new Sink(parser, opts);
    let settled = false;
    const cleanup = () => {
      stream.off('data', ondata);
      stream.off('end', onend);
      stream.off('error', fail);
      stream.off('close', onclose);
    };

    function fail(err) {
      if (settled) return;
      settled = true;
      cleanup();
      sink.close();
      stream.destroy();
      reject(err);
    }

    function ondata(chunk) {
      if (settled) return;
      try {
        sink.write(toBuffer(chunk));
        if (parser.done) {
          settled = true;
          cleanup();
          stream.destroy();
          sink.end();
          resolve();
          return;
        }
        const p = sink.pause();
        if (p !== null) {
          stream.pause();
          PromisePrototypeThen(p, () => {
            if (!settled) stream.resume();
          }, fail);
        }
      } catch (err) {
        fail(err);
      }
    }

    function onend() {
      if (settled) return;
      settled = true;
      cleanup();
      try {
        sink.end();
        resolve();
      } catch (err) {
        reject(err);
      }
    }

    function onclose() {
      fail(new ERR_TAR_INVALID_ARCHIVE('the source stream closed before its end'));
    }
    stream.on('data', ondata);
    stream.on('end', onend);
    stream.on('error', fail);
    stream.on('close', onclose);
    // Errors after the end of the archive are not ours to report.
    stream.on('error', noop);
  });
}

module.exports = {
  Sink,
  closeFile,
  feedFd,
  feedFile,
  feedFileSync,
  feedInput,
  feedInputSync,
  openFile,
};
