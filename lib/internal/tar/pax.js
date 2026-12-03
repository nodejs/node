'use strict';

// POSIX pax extended header records: "<length> <key>=<value>\n".

const {
  ArrayPrototypePush,
  Number,
  NumberIsFinite,
  NumberIsSafeInteger,
  StringPrototypeCharCodeAt,
} = primordials;

const { toDate } = require('internal/tar/header');

// The records of a pax header. Object.prototype is not in its prototype
// chain, so that any key is safe ('__proto__' included). Unlike a plain
// null-prototype object, V8 keeps these objects in fast mode, which makes
// them several times faster to fill and to read.
function PaxRecords() {}
PaxRecords.prototype = { __proto__: null };

// Keys that are common enough to be compared rather than decoded, by length.
const KNOWN_KEYS = [
  'path', 'linkpath', 'size', 'uid', 'gid', 'uname', 'gname', 'mtime',
  'atime', 'ctime', 'charset', 'comment', 'hdrcharset',
  'GNU.sparse.name', 'GNU.sparse.major', 'GNU.sparse.minor',
  'GNU.sparse.realsize', 'GNU.sparse.size', 'GNU.sparse.numblocks',
  'SCHILY.dev', 'SCHILY.ino', 'SCHILY.nlink', 'SCHILY.fflags',
  'LIBARCHIVE.creationtime',
];
const keysByLength = [];
for (let i = 0; i < KNOWN_KEYS.length; i++) {
  const key = KNOWN_KEYS[i];
  while (keysByLength.length <= key.length) ArrayPrototypePush(keysByLength, null);
  keysByLength[key.length] ??= [];
  ArrayPrototypePush(keysByLength[key.length], key);
}

function matches(buf, start, key) {
  for (let i = 0; i < key.length; i++) {
    if (buf[start + i] !== StringPrototypeCharCodeAt(key, i)) return false;
  }
  return true;
}

function readKey(buf, start, end) {
  const length = end - start;
  const keys = length < keysByLength.length ? keysByLength[length] : null;
  if (keys !== null) {
    for (let k = 0; k < keys.length; k++) {
      if (matches(buf, start, keys[k])) return keys[k];
    }
  }
  return buf.utf8Slice(start, end);
}

// Parses the records of a pax extended header. Malformed trailing data
// (including NUL padding) stops the parse; what was read so far is kept.
function parsePax(buf, into = new PaxRecords()) {
  const len = buf.length;
  let i = 0;
  while (i < len) {
    let j = i;
    let recLen = 0;
    while (j < len) {
      const c = buf[j];
      if (c < 0x30 || c > 0x39) break;
      recLen = recLen * 10 + (c - 0x30);
      j++;
    }
    if (j === i || buf[j] !== 0x20 || recLen <= j - i + 1 || i + recLen > len) {
      break;
    }
    const recEnd = i + recLen;
    let eq = j + 1;
    while (eq < recEnd && buf[eq] !== 0x3d) eq++;
    if (eq >= recEnd) {
      break;
    }
    const key = readKey(buf, j + 1, eq);
    // The record ends with a newline that is not part of the value.
    const valueEnd = buf[recEnd - 1] === 0x0a ? recEnd - 1 : recEnd;
    into[key] = buf.utf8Slice(eq + 1, valueEnd);
    i = recEnd;
  }
  return into;
}

function paxDate(value) {
  const n = Number(value);
  return NumberIsFinite(n) ? toDate(n) : null;
}

function paxInt(value) {
  const n = Number(value);
  return NumberIsSafeInteger(n) && n >= 0 ? n : -1;
}

// Applies pax records to an entry. Empty values mean "no override", except
// for the path and the size, which node-tar takes as they are: an empty path
// (the entry is then dropped by the parser) and a size of zero.
//
// A global header does not name entries: its path is ignored, and its
// linkpath is left to the parser.
function applyPax(entry, pax, global) {
  let v;
  if (!global) {
    v = pax.path;
    if (v !== undefined) entry.path = v;
    v = pax['GNU.sparse.name'];
    if (v) entry.path = v;
    v = pax.linkpath;
    if (v) entry.linkpath = v;
  }
  v = pax.size;
  if (v !== undefined) {
    const n = paxInt(v);
    if (n >= 0) entry.size = n;
  }
  v = pax.uid;
  if (v) {
    const n = paxInt(v);
    if (n >= 0) entry.uid = n;
  }
  v = pax.gid;
  if (v) {
    const n = paxInt(v);
    if (n >= 0) entry.gid = n;
  }
  v = pax.uname;
  if (v) entry.uname = v;
  v = pax.gname;
  if (v) entry.gname = v;
  v = pax.mtime;
  if (v) {
    const d = paxDate(v);
    if (d !== null) entry.mtime = d;
  }
  v = pax.atime;
  if (v) entry.atime = paxDate(v);
  v = pax.ctime;
  if (v) entry.ctime = paxDate(v);
}

module.exports = {
  PaxRecords,
  applyPax,
  parsePax,
};
