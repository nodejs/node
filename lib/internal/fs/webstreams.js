'use strict';

const {
  ArrayBufferIsView,
  MathMin,
  Promise,
  Uint8Array,
} = primordials;

const {
  ERR_INVALID_ARG_TYPE,
  ERR_OUT_OF_RANGE,
  ERR_SYSTEM_ERROR,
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
  TextDecoderStream,
} = require('internal/webstreams/encoding');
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
        __proto__: null,
        path: null,
        fd: getValidatedFd(fdRaw, 'options.fd'),
        handle: null,
      };
    }
    if (FileHandle.isFileHandle(fdRaw)) {
      return { __proto__: null, path: null, fd: fdRaw.fd, handle: fdRaw };
    }
    throw new ERR_INVALID_ARG_TYPE('options.fd', ['number', 'FileHandle'], fdRaw);
  }
  const resolvedPath = toPathIfFileURL(path);
  validatePath(resolvedPath);
  return { __proto__: null, path: resolvedPath, fd: null, handle: null };
}

function getReadSource(io, start, end, highWaterMark) {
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

  return {
    __proto__: null,
    type: 'bytes',
    autoAllocateChunkSize: highWaterMark,
    start: () => {},
    pull: async (controller) => {
      const byobRequest = controller.byobRequest;
      const rem = remaining();

      let view;
      let length = highWaterMark;
      if (byobRequest != null) {
        view = byobRequest.view;
        length = MathMin(view.byteLength, rem);
      } else {
        // No pending pull-into: prefetch into a fresh buffer and enqueue.
        length = MathMin(highWaterMark, rem);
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
    },
    cancel: async () => {
      await finish();
    },
  };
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

  const highWaterMark = options.highWaterMark ??
    (getUserDefaultHighWaterMark() ?? DEFAULT_HIGH_WATER_MARK);

  const io = { __proto__: null };
  io.path = resolvedPath;
  io.fd = fd;
  io.handle = handle;
  io.flags = flags;
  io.mode = mode;
  io.autoClose = autoClose;
  io.isPreOpened = fd != null || handle != null;

  const stream = new ReadableStream(
    getReadSource(io, start, end, highWaterMark),
    { highWaterMark },
  );

  const encoding = options.encoding;
  if (encoding != null && encoding !== 'buffer') {
    return stream.pipeThrough(new TextDecoderStream(encoding));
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

  const highWaterMark = options.highWaterMark ?? DEFAULT_WRITE_HIGH_WATER_MARK;
  const encoding = options.encoding == null ? 'utf8' : options.encoding;

  const io = { __proto__: null };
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
        throw new ERR_SYSTEM_ERROR('write failed');
      }
      offset += bytesWritten;
      if (writePosition !== undefined) writePosition += bytesWritten;
    }
  }

  async function close() {
    if (autoClose) {
      if (handle != null) {
        await handle.close();
      } else if (io.fd != null) {
        await closeFd(io.fd);
        io.fd = null;
      }
    }
  }

  const sink = {
    __proto__: null,
    start: async () => { await open(); },
    write: (chunk) => writeAll(chunk),
    close: async () => { await close(); },
    abort: async () => { await close(); },
  };

  const strategy = {
    __proto__: null,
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
