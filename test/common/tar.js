'use strict';

// A minimal tar writer for crafting archives in tests, including broken and
// malicious ones.

const { mkdtempSync } = require('node:fs');
const { join } = require('node:path');
const tmpdir = require('./tmpdir');

function octal(buf, off, len, value) {
  const s = value.toString(8).padStart(len - 1, '0');
  buf.write(s, off, len - 1, 'ascii');
  buf[off + len - 1] = 0;
}

function checksum(block) {
  block.fill(0x20, 148, 156);
  let sum = 0;
  for (let i = 0; i < 512; i++) sum += block[i];
  block.write(`${sum.toString(8).padStart(6, '0')}\0 `, 148, 8, 'ascii');
}

const TYPE_FLAGS = {
  file: '0',
  link: '1',
  symlink: '2',
  char: '3',
  block: '4',
  dir: '5',
  fifo: '6',
  pax: 'x',
  globalPax: 'g',
  gnuLongPath: 'L',
  gnuLongLink: 'K',
};

// One header block. `name` must fit in 100 bytes (use pax otherwise).
function header({
  name,
  type = 'file',
  size = 0,
  mode = type === 'dir' ? 0o755 : 0o644,
  uid = 1000,
  gid = 1000,
  mtime = 1700000000,
  linkname = '',
  uname = 'user',
  gname = 'group',
  prefix = '',
  format = 'ustar',
  rawSize = null,
  rawMtime = null,
}) {
  const block = Buffer.alloc(512);
  block.write(name, 0, 100, 'utf8');
  octal(block, 100, 8, mode);
  octal(block, 108, 8, uid);
  octal(block, 116, 8, gid);
  if (rawSize !== null) {
    rawSize.copy(block, 124);
  } else {
    octal(block, 124, 12, size);
  }
  if (rawMtime !== null) {
    rawMtime.copy(block, 136);
  } else {
    octal(block, 136, 12, mtime);
  }
  block.write(TYPE_FLAGS[type] ?? type, 156, 1, 'ascii');
  block.write(linkname, 157, 100, 'utf8');
  if (format === 'ustar') {
    block.write('ustar\0', 257, 6, 'ascii');
    block.write('00', 263, 2, 'ascii');
  } else if (format === 'gnu') {
    block.write('ustar  \0', 257, 8, 'ascii');
  }
  if (format !== 'v7') {
    block.write(uname, 265, 32, 'utf8');
    block.write(gname, 297, 32, 'utf8');
    octal(block, 329, 8, 0);
    octal(block, 337, 8, 0);
  }
  if (prefix) block.write(prefix, 345, 155, 'utf8');
  checksum(block);
  return block;
}

function pad(data) {
  const rem = data.length % 512;
  return rem === 0 ? data : Buffer.concat([data, Buffer.alloc(512 - rem)]);
}

function paxRecords(records) {
  let out = '';
  for (const [key, value] of Object.entries(records)) {
    const body = ` ${key}=${value}\n`;
    const len = Buffer.byteLength(body);
    let total = len + String(len).length;
    if (String(total).length !== String(len).length) total = len + String(total).length;
    out += total + body;
  }
  return Buffer.from(out);
}

// Builds an archive from entry descriptions:
//   { name, type, data, linkname, mode, mtime, pax: {...}, gnuLongPath, ... }
function makeTar(entries, { end = true } = {}) {
  const parts = [];
  for (const e of entries) {
    if (e.raw) {
      parts.push(e.raw);
      continue;
    }
    if (e.globalPax) {
      const body = paxRecords(e.globalPax);
      parts.push(header({ name: 'pax_global_header', type: 'globalPax', size: body.length }), pad(body));
    }
    if (e.pax) {
      const body = paxRecords(e.pax);
      parts.push(header({ name: 'PaxHeader/x', type: 'pax', size: body.length }), pad(body));
    }
    if (e.gnuLongPath) {
      const body = Buffer.from(`${e.gnuLongPath}\0`);
      parts.push(header({ name: '././@LongLink', type: 'gnuLongPath', size: body.length, format: 'gnu' }), pad(body));
    }
    if (e.gnuLongLink) {
      const body = Buffer.from(`${e.gnuLongLink}\0`);
      parts.push(header({ name: '././@LongLink', type: 'gnuLongLink', size: body.length, format: 'gnu' }), pad(body));
    }
    const data = e.data === undefined ? Buffer.alloc(0) : Buffer.from(e.data);
    parts.push(header({ ...e, size: e.size ?? data.length }));
    if (data.length > 0) parts.push(pad(data));
  }
  if (end) parts.push(Buffer.alloc(1024));
  return Buffer.concat(parts);
}

// A new directory under the test's temporary directory, which the caller
// must have refreshed.
function tempDir() {
  return mkdtempSync(join(tmpdir.path, 'tar-'));
}

// Splits a buffer in chunks of random sizes, deterministically.
function randomChunks(buf, seed = 1, max = 700) {
  const chunks = [];
  let i = 0;
  while (i < buf.length) {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    const n = 1 + (seed % max);
    chunks.push(buf.subarray(i, i + n));
    i += n;
  }
  return chunks;
}

module.exports = {
  header,
  makeTar,
  paxRecords,
  randomChunks,
  tempDir,
};
