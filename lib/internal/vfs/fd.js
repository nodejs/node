'use strict';

const {
  ArrayBufferIsView,
  FunctionPrototypeBind,
  ObjectDefineProperty,
  SafeMap,
  Symbol,
} = primordials;

const { Buffer } = require('buffer');

// Private symbols
const kFd = Symbol('kFd');
const kEntry = Symbol('kEntry');

// VFS FDs use bit 30 set to avoid conflicts with real OS fds.
// Real fds are small non-negative integers; VFS fds start at 0x40000000.
const VFS_FD_MASK = 0x40000000;
let nextFd = 0;

// Global registry of open virtual file descriptors
const openFDs = new SafeMap();

/**
 * Represents an open virtual file descriptor.
 * Wraps a VirtualFileHandle from the provider.
 */
class VirtualFD {
  /**
   * @param {number} fd The file descriptor number
   * @param {VirtualFileHandle} entry The virtual file handle
   */
  constructor(fd, entry) {
    this[kFd] = fd;
    this[kEntry] = entry;
  }

  /**
   * Gets the file descriptor number.
   * @returns {number}
   */
  get fd() {
    return this[kFd];
  }

  /**
   * Gets the file handle.
   * @returns {VirtualFileHandle}
   */
  get entry() {
    return this[kEntry];
  }

  getAsyncId() {
    return this[kFd];
  }

  async close() {
    await this[kEntry].close();
    closeVirtualFd(this[kFd]);
  }

  closeSync() {
    this[kEntry].closeSync();
    closeVirtualFd(this[kFd]);
  }
}

const vfsFileHandleMethods = [
  'appendFile', 'chmod', 'chown', 'datasync', 'sync', 'read', 'readv',
  'readFile', 'stat', 'truncate', 'utimes', 'write', 'writev', 'writeFile',
];

// fs.promises FileHandle.read()/write() normalize their arguments (defaults for
// offset/length/position, the options-object forms, and string writes) before
// reaching the binding. Binding the VirtualFileHandle methods directly skipped
// that normalization, so e.g. fh.read(buffer) returned bytesRead: NaN and
// fh.write(string) threw. See https://github.com/nodejs/node/issues/68502.
async function vfsHandleRead(entry, bufferOrParams, offset, length, position) {
  let buffer = bufferOrParams;
  if (!ArrayBufferIsView(buffer)) {
    // fh.read(options)
    ({
      buffer = Buffer.alloc(16384),
      offset = 0,
      length = buffer.byteLength - offset,
      position = null,
    } = bufferOrParams ?? {});
  } else if (offset !== null && typeof offset === 'object') {
    // fh.read(buffer, options)
    ({
      offset = 0,
      length = buffer.byteLength - offset,
      position = null,
    } = offset);
  }
  offset ??= 0;
  length ??= buffer.byteLength - offset;
  position ??= null;
  return entry.read(buffer, offset, length, position);
}

async function vfsHandleWrite(entry, buffer, offsetOrOptions, length, position) {
  if (typeof buffer === 'string') {
    // fh.write(string[, position[, encoding]])
    const encoding = typeof length === 'string' ? length : 'utf8';
    const pos = typeof offsetOrOptions === 'number' ? offsetOrOptions : null;
    buffer = Buffer.from(buffer, encoding);
    return entry.write(buffer, 0, buffer.byteLength, pos);
  }
  let offset = offsetOrOptions;
  if (typeof offset === 'object' && offset !== null) {
    // fh.write(buffer, options)
    ({
      offset = 0,
      length = buffer.byteLength - offset,
      position = null,
    } = offsetOrOptions);
  }
  offset ??= 0;
  length ??= buffer.byteLength - offset;
  if (typeof position !== 'number') {
    position = null;
  }
  return entry.write(buffer, offset, length, position);
}

let FileHandle;

function createVfsFileHandle(vfd) {
  FileHandle ??= require('internal/fs/promises').FileHandle;
  const fileHandle = new FileHandle(vfd);
  const entry = vfd.entry;
  for (let i = 0; i < vfsFileHandleMethods.length; i++) {
    const method = vfsFileHandleMethods[i];
    ObjectDefineProperty(fileHandle, method, {
      __proto__: null,
      configurable: true,
      value: method === 'read' ?
        (bufferOrParams, offset, length, position) =>
          vfsHandleRead(entry, bufferOrParams, offset, length, position) :
        method === 'write' ?
          (buffer, offsetOrOptions, length, position) =>
            vfsHandleWrite(entry, buffer, offsetOrOptions, length, position) :
          FunctionPrototypeBind(entry[method], entry),
      writable: true,
    });
  }
  return fileHandle;
}

/**
 * Opens a virtual file and returns its file descriptor.
 * @param {VirtualFileHandle} entry The virtual file handle
 * @returns {number} The file descriptor
 */
function openVirtualFd(entry) {
  const fd = VFS_FD_MASK | nextFd++;
  const vfd = new VirtualFD(fd, entry);
  openFDs.set(fd, vfd);
  return fd;
}

/**
 * Gets a VirtualFD by its file descriptor number.
 * @param {number} fd The file descriptor number
 * @returns {VirtualFD|undefined}
 */
function getVirtualFd(fd) {
  return openFDs.get(fd);
}

/**
 * Closes a virtual file descriptor.
 * @param {number} fd The file descriptor number
 * @returns {boolean} True if the fd was found and closed
 */
function closeVirtualFd(fd) {
  return openFDs.delete(fd);
}

module.exports = {
  VFS_FD_MASK,
  VirtualFD,
  createVfsFileHandle,
  openVirtualFd,
  getVirtualFd,
  closeVirtualFd,
};
