'use strict';

// Compression detection and synchronous, streaming decompression.

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  RegExpPrototypeExec,
} = primordials;

const {
  codes: {
    ERR_TAR_INVALID_ARCHIVE,
    ERR_TAR_UNSUPPORTED_FEATURE,
  },
} = require('internal/errors');
const { Buffer } = require('buffer');

// `internal/tar` is required from `lib/zlib.js`, so it must not require the
// public `zlib` facade at load time (its module.exports is not yet
// populated). Decompression is only needed once an archive is read, well
// after `zlib.js` has finished loading.
let zlib;
function lazyZlib() {
  zlib ??= require('zlib');
  return zlib;
}

const GZIP = 'gzip';
const ZSTD = 'zstd';
const BROTLI = 'brotli';

// Bytes needed by detect().
const DETECT_LENGTH = 6;

const kBrotliName = /\.(?:tbr|br)$/i;

// Detects the compression of an archive from its first bytes. Returns null
// for (apparently) uncompressed data.
function detect(head, file) {
  if (head.length >= 2 && head[0] === 0x1f && head[1] === 0x8b) {
    return GZIP;
  }
  if (head.length >= 4 && head[0] === 0x28 && head[1] === 0xb5 && head[2] === 0x2f && head[3] === 0xfd) {
    return ZSTD;
  }
  if (head.length >= 3 && head[0] === 0x42 && head[1] === 0x5a && head[2] === 0x68) {
    throw new ERR_TAR_UNSUPPORTED_FEATURE('bzip2 compression');
  }
  if (head.length >= 6 && head[0] === 0xfd && head[1] === 0x37 && head[2] === 0x7a &&
      head[3] === 0x58 && head[4] === 0x5a && head[5] === 0x00) {
    throw new ERR_TAR_UNSUPPORTED_FEATURE('xz compression');
  }
  // Brotli has no magic number: rely on the file name.
  if (typeof file === 'string' && RegExpPrototypeExec(kBrotliName, file) !== null) {
    return BROTLI;
  }
  return null;
}

function resolveCompression(option, head, file) {
  if (option === false) return null;
  if (option === GZIP || option === ZSTD || option === BROTLI) return option;
  if (option === true) return GZIP;
  return detect(head, file);
}

const OUT_CHUNK = 256 * 1024;

// Output buffers of the `reuse` decompressors, kept for the next ones: a
// fresh buffer costs as much as decompressing a small archive.
const spareOut = [];
const MAX_SPARE_OUT = 2;

function createDecompressStream(kind) {
  const options = { __proto__: null, chunkSize: OUT_CHUNK };
  switch (kind) {
    case GZIP:
      return lazyZlib().createGunzip(options);
    case ZSTD:
      return lazyZlib().createZstdDecompress(options);
    default:
      return lazyZlib().createBrotliDecompress(options);
  }
}

// A synchronous, streaming decompressor. The public zlib API only offers
// one-shot synchronous decompression, which needs the whole input and output
// in memory and concatenates the output. This drives the zlib handle of a
// decompression stream directly instead. Output buffers are:
//  - with `reuse`, a single buffer: `onchunk` gets views of it that are valid
//    only during the call;
//  - with `pool`, buffers from the pool, filled up before moving on;
//  - otherwise, fresh buffers, filled up before moving on.
class SyncDecompressor {
  constructor(kind, onchunk, reuse, pool = null) {
    this.kind = kind;
    this.onchunk = onchunk;
    this.reuse = reuse;
    this.pool = pool;
    this.stream = createDecompressStream(kind);
    this.handle = this.stream._handle;
    this.state = this.stream._writeState;
    this.flushFlag = this.stream._defaultFlushFlag;
    this.finishFlag = this.stream._finishFlushFlag;
    this.out = null;
    this.outOff = 0;
    this.error = null;
    this.ended = false;
    // Bytes produced so far.
    this.produced = 0;
    // Errors are reported synchronously by writeSync() through onerror.
    this.handle.onerror = (message) => {
      this.error = new ERR_TAR_INVALID_ARCHIVE(`${kind} decompression failed: ${message}`);
    };
    this.#nextOut();
  }

  write(input) {
    this.#run(input, this.flushFlag);
  }

  end() {
    if (this.ended) return;
    this.ended = true;
    try {
      this.#run(Buffer.alloc(0), this.finishFlag);
    } finally {
      this.close();
    }
  }

  close() {
    if (this.handle !== null) {
      this.handle.onerror = null;
      this.handle = null;
      this.stream.close();
    }
    if (this.out !== null) {
      if (this.pool !== null) this.pool.release(this.out);
      else if (this.reuse && spareOut.length < MAX_SPARE_OUT) ArrayPrototypePush(spareOut, this.out);
      this.out = null;
    }
  }

  #nextOut() {
    if (this.pool !== null) {
      if (this.out !== null) this.pool.release(this.out);
      this.out = this.pool.get();
    } else {
      this.out = (this.reuse ? ArrayPrototypePop(spareOut) : undefined) ?? Buffer.allocUnsafeSlow(OUT_CHUNK);
    }
    this.outOff = this.produced & 511;
  }

  #run(input, flag) {
    const handle = this.handle;
    const state = this.state;
    let inOff = 0;
    let inLen = input.length;
    for (;;) {
      const out = this.out;
      const off = this.outOff;
      const room = out.length - off;
      handle.writeSync(flag, input, inOff, inLen, out, off, room);
      if (this.error !== null) {
        const err = this.error;
        this.close();
        throw err;
      }
      const availOut = state[0];
      const availIn = state[1];
      const have = room - availOut;
      inOff += inLen - availIn;
      inLen = availIn;
      if (have > 0) {
        this.produced += have;
        // Reused, the buffer is filled again from the start, at the same
        // offset modulo 512 as the output in the archive: headers stay
        // aligned in memory, which makes them faster to check.
        this.outOff = this.reuse ? this.produced & 511 : off + have;
        this.onchunk(have === out.length ? out : out.subarray(off, off + have));
        // The consumer may have closed the decompressor.
        if (this.handle === null) return;
      }
      if (availOut === 0) {
        // Output full: there may be more.
        if (!this.reuse) this.#nextOut();
        continue;
      }
      break;
    }
  }
}

module.exports = {
  DETECT_LENGTH,
  SyncDecompressor,
  resolveCompression,
};
