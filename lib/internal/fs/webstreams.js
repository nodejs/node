'use strict';

const {
  ArrayBufferIsView,
  MathMin,
  Promise,
  Uint8Array,
} = primordials;

const {
  ERR_INVALID_ARG_TYPE,
  ERR_OPERATION_FAILED,
  ERR_OUT_OF_RANGE,
} = require('internal/errors').codes;
const {
  kEmptyObject,
} = require('internal/util');
const { isAnyArrayBuffer } = require('internal/util/types');
const {
  parseFileMode,
  validateBoolean,
  validateInteger,
} = require('internal/validators');
const {
  ReadableStream,
} = require('internal/webstreams/readablestream');
const {
  WritableStream,
} = require('internal/webstreams/writablestream');
const {
  TransformStream,
} = require('internal/webstreams/transformstream');
const { StringDecoder } = require('string_decoder');
const fs = require('fs');
const { FileHandle } = require('internal/fs/promises');
const { Buffer } = require('buffer');
const {
  copyObject,
  getOptions,
  getValidatedFd,
  validatePath,
} = require('internal/fs/utils');
const { toPathIfFileURL } = require('internal/url');
const { getUserDefaultHighWaterMark } = require('internal/streams/state');

const DEFAULT_HIGH_WATER_MARK = 64 * 1024;
const DEFAULT_WRITE_HIGH_WATER_MARK = 16 * 1024;
const MAX_ZERO_BYTE_WRITE_RETRIES = 5;

function openFd(path, flags, mode) {
  return new Promise((resolve, reject) => {
    fs.open(path, flags, mode, (err, fd) => {
      if (err) reject(err);
      else resolve(fd);
    });
  });
}

function closeFd(fd) {
  return new Promise((resolve, reject) => {
    fs.close(fd, (err) => {
      if (err) reject(err);
      else resolve();
    });
  });
}

function readFd(fd, buffer, offset, length, position) {
  return new Promise((resolve, reject) => {
    fs.read(fd, buffer, offset, length, position, (err, bytesRead) => {
      if (err) reject(err);
      else resolve(bytesRead);
    });
  });
}

function writeFd(fd, buffer, offset, length, position) {
  return new Promise((resolve, reject) => {
    fs.write(fd, buffer, offset, length, position, (err, bytesWritten) => {
      if (err) reject(err);
      else resolve(bytesWritten);
    });
  });
}

function resolveSource(path, options) {
  const fdRaw = options.fd;
  if (fdRaw != null) {
    if (typeof fdRaw === 'number') {
      return {
        __proto__: kEmptyObject,
        path: null,
        fd: getValidatedFd(fdRaw, 'options.fd'),
        handle: null,
      };
    }
    if (FileHandle.isFileHandle(fdRaw)) {
      return { __proto__: kEmptyObject, path: null, fd: fdRaw.fd, handle: fdRaw };
    }
    throw new ERR_INVALID_ARG_TYPE('options.fd', ['number', 'FileHandle'], fdRaw);
  }
  const resolvedPath = toPathIfFileURL(path);
  validatePath(resolvedPath);
  return { __proto__: kEmptyObject, path: resolvedPath, fd: null, handle: null };
}

function getReadSource(io, start, end, chunkSize) {
  const positional = start !== undefined;
  let pos = start;
  let readTotal = 0;
  let opened = io.isPreOpened;
  let done = false;

  async function open() {
    if (opened) return;
    io.fd = await openFd(io.path, io.flags, io.mode);
    opened = true;
  }

  async function readInto(view, length) {
    await open();
    if (io.handle != null) {
      const { bytesRead } = await io.handle.read(view, 0, length, pos);
      return bytesRead;
    }
    return readFd(io.fd, view, 0, length, pos);
  }

  async function finish() {
    if (done) return;
    done = true;
    if (io.autoClose) {
      if (io.handle != null) {
        await io.handle.close();
      } else if (io.fd != null) {
        await closeFd(io.fd);
        io.fd = null;
      }
    }
  }

  function remaining() {
    if (positional) return end - pos + 1;
    if (end !== Infinity) return end - readTotal + 1;
    return Infinity;
  }

  async function pull(controller) {
    const byobRequest = controller.byobRequest;
    const rem = remaining();

    let view;
    let length;
    if (byobRequest != null) {
      view = byobRequest.view;
      length = MathMin(view.byteLength, rem);
    } else {
      // No pending pull-into: prefetch into a fresh buffer and enqueue.
      length = MathMin(chunkSize, rem);
      view = Buffer.allocUnsafeSlow(length);
    }

    if (length <= 0) {
      await finish();
      controller.close();
      if (byobRequest != null) byobRequest.respond(0);
      return;
    }

    const bytesRead = await readInto(view, length);
    if (bytesRead === 0) {
      await finish();
      controller.close();
      if (byobRequest != null) byobRequest.respond(0);
      return;
    }

    if (positional) pos += bytesRead;
    readTotal += bytesRead;

    if (byobRequest != null) {
      byobRequest.respond(bytesRead);
    } else {
      controller.enqueue(new Uint8Array(view.buffer, view.byteOffset, bytesRead));
    }
  }

  return {
    __proto__: kEmptyObject,
    type: 'bytes',
    autoAllocateChunkSize: chunkSize,
    start: () => {},
    pull: async (controller) => {
      try {
        await pull(controller);
      } catch (err) {
        // The stream errors without calling cancel(), so release the file
        // here. The read error takes precedence over a close error.
        try {
          await finish();
        } catch {
          // Ignore.
        }
        throw err;
      }
    },
    cancel: async () => {
      await finish();
    },
  };
}

function createStringDecoderStream(encoding) {
  // Decode like fs.createReadStream() does, so that every Buffer encoding is
  // supported and characters split across chunks are reassembled.
  const decoder = new StringDecoder(encoding);
  return new TransformStream({
    __proto__: kEmptyObject,
    transform(chunk, controller) {
      const string = decoder.write(chunk);
      if (string.length > 0) controller.enqueue(string);
    },
    flush(controller) {
      const string = decoder.end();
      if (string.length > 0) controller.enqueue(string);
    },
  });
}

function getHighWaterMark(options, defaultValue) {
  const highWaterMark = options.highWaterMark ??
    (getUserDefaultHighWaterMark() ?? defaultValue);
  validateInteger(highWaterMark, 'options.highWaterMark', 0);
  return highWaterMark;
}

function createWebReadable(path, options = kEmptyObject) {
  options = copyObject(getOptions(options, kEmptyObject));

  const { path: resolvedPath, fd, handle } = resolveSource(path, options);

  const flags = options.flags === undefined ? 'r' : options.flags;
  const mode = parseFileMode(options.mode, 'options.mode', 0o666);

  const start = options.start;
  if (start !== undefined) validateInteger(start, 'start', 0);

  let end = options.end;
  if (end === undefined) {
    end = Infinity;
  } else if (end !== Infinity) {
    validateInteger(end, 'end', 0);
  }
  if (start !== undefined && end !== Infinity && start > end) {
    throw new ERR_OUT_OF_RANGE(
      'start',
      `<= "end" (here: ${end})`,
      start,
    );
  }

  const autoClose = options.autoClose === undefined ? true : options.autoClose;
  validateBoolean(autoClose, 'options.autoClose');

  const highWaterMark = getHighWaterMark(options, DEFAULT_HIGH_WATER_MARK);
  // A highWaterMark of 0 disables read-ahead but reads still need a size.
  const chunkSize = highWaterMark > 0 ? highWaterMark : DEFAULT_HIGH_WATER_MARK;

  const io = { __proto__: kEmptyObject };
  io.path = resolvedPath;
  io.fd = fd;
  io.handle = handle;
  io.flags = flags;
  io.mode = mode;
  io.autoClose = autoClose;
  io.isPreOpened = fd != null || handle != null;

  const stream = new ReadableStream(
    getReadSource(io, start, end, chunkSize),
    { highWaterMark },
  );

  const encoding = options.encoding;
  if (encoding != null && encoding !== 'buffer') {
    return stream.pipeThrough(createStringDecoderStream(encoding));
  }

  return stream;
}

function createWebWritable(path, options = kEmptyObject) {
  options = copyObject(getOptions(options, kEmptyObject));

  const { path: resolvedPath, fd, handle } = resolveSource(path, options);

  const flags = options.flags === undefined ? 'w' : options.flags;
  const mode = parseFileMode(options.mode, 'options.mode', 0o666);

  const start = options.start;
  if (start !== undefined) {
    validateInteger(start, 'start', 0);
  }

  const autoClose = options.autoClose === undefined ? true : options.autoClose;
  validateBoolean(autoClose, 'options.autoClose');

  const highWaterMark = getHighWaterMark(options, DEFAULT_WRITE_HIGH_WATER_MARK);
  const encoding = options.encoding == null ? 'utf8' : options.encoding;

  const io = { __proto__: kEmptyObject };
  io.path = resolvedPath;
  io.fd = fd;
  io.handle = handle;
  io.flags = flags;
  io.mode = mode;
  io.autoClose = autoClose;
  io.isPreOpened = fd != null || handle != null;

  let opened = io.isPreOpened;
  let writePosition = start;

  async function open() {
    if (opened) return;
    io.fd = await openFd(io.path, io.flags, io.mode);
    opened = true;
  }

  async function writeAll(chunk) {
    try {
      await writeChunk(chunk);
    } catch (err) {
      // The stream errors without calling abort(), so release the file
      // here. The write error takes precedence over a close error.
      try {
        await close();
      } catch {
        // Ignore.
      }
      throw err;
    }
  }

  async function writeChunk(chunk) {
    await open();

    let buffer;
    if (Buffer.isBuffer(chunk)) {
      // Reuse the Buffer directly to avoid allocating a view per chunk.
      buffer = chunk;
    } else if (typeof chunk === 'string') {
      buffer = Buffer.from(chunk, encoding);
    } else if (isAnyArrayBuffer(chunk)) {
      buffer = Buffer.from(chunk);
    } else if (ArrayBufferIsView(chunk)) {
      buffer = Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
    } else {
      throw new ERR_INVALID_ARG_TYPE(
        'chunk',
        ['string', 'Buffer', 'ArrayBuffer', 'Uint8Array'],
        chunk,
      );
    }

    let offset = 0;
    let retries = 0;
    while (offset < buffer.length) {
      let bytesWritten;
      if (handle != null) {
        ({ bytesWritten } = await handle.write(
          buffer,
          offset,
          buffer.length - offset,
          writePosition,
        ));
      } else {
        bytesWritten = await writeFd(
          io.fd,
          buffer,
          offset,
          buffer.length - offset,
          writePosition,
        );
      }
      if (bytesWritten === 0) {
        // Same policy as filehandle.writer(): retry a few times before
        // giving up.
        if (++retries > MAX_ZERO_BYTE_WRITE_RETRIES) {
          throw new ERR_OPERATION_FAILED('write failed after retries');
        }
        continue;
      }
      retries = 0;
      offset += bytesWritten;
      if (writePosition !== undefined) writePosition += bytesWritten;
    }
  }

  let closed = false;
  async function close() {
    if (!autoClose || closed) return;
    closed = true;
    if (handle != null) {
      await handle.close();
    } else if (io.fd != null) {
      const fd = io.fd;
      io.fd = null;
      await closeFd(fd);
    }
  }

  const sink = {
    __proto__: kEmptyObject,
    start: async () => { await open(); },
    write: (chunk) => writeAll(chunk),
    close: async () => { await close(); },
    abort: async () => { await close(); },
  };

  const strategy = {
    __proto__: kEmptyObject,
    highWaterMark,
    size(chunk) {
      if (typeof chunk === 'string') return Buffer.byteLength(chunk);
      if (isAnyArrayBuffer(chunk)) return chunk.byteLength;
      if (ArrayBufferIsView(chunk)) return chunk.byteLength;
      return 1;
    },
  };

  return new WritableStream(sink, strategy);
}

module.exports = {
  createWebReadable,
  createWebWritable,
};
