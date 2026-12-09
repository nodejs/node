'use strict';

// Decoding of 512-byte tar header blocks (v7, ustar, GNU and the header part
// of pax archives). Everything here works on raw bytes: no intermediate
// strings are allocated for numeric fields.

const {
  Date,
  DatePrototypeGetTime,
  Int32Array,
  NumberIsNaN,
  StringPrototypeCharCodeAt,
  Uint8Array,
} = primordials;

const { Buffer } = require('buffer');

const BLOCK_SIZE = 512;

// Field offsets and lengths, from the ustar specification.
const NAME = 0;
const NAME_LEN = 100;
const MODE = 100;
const UID = 108;
const GID = 116;
const SIZE = 124;
const MTIME = 136;
const CHKSUM = 148;
const TYPEFLAG = 156;
const LINKNAME = 157;
const MAGIC = 257;
const UNAME = 265;
const UNAME_LEN = 32;
const GNAME = 297;
const DEVMAJOR = 329;
const DEVMINOR = 337;
const PREFIX = 345;
const PREFIX_LEN = 155;
const GNU_ATIME = 345;
const GNU_CTIME = 357;

// Header formats, detected from the magic field.
const FORMAT_V7 = 0;
const FORMAT_USTAR = 1;
const FORMAT_GNU = 2;

const TYPE_PAX = 0x78;
const TYPE_PAX_GLOBAL = 0x67;
const TYPE_GNU_LONG_PATH = 0x4c;
const TYPE_GNU_LONG_LINK = 0x4b;
const TYPE_OLD_PAX = 0x58;

// Type flag byte -> type name. Names follow the common tar vocabulary.
const typeNames = [];
for (let i = 0; i < 256; i++) typeNames[i] = 'Unsupported';
typeNames[0] = 'File';
typeNames[0x30] = 'File'; // '0'
typeNames[0x31] = 'Link'; // '1'
typeNames[0x32] = 'SymbolicLink'; // '2'
typeNames[0x33] = 'CharacterDevice'; // '3'
typeNames[0x34] = 'BlockDevice'; // '4'
typeNames[0x35] = 'Directory'; // '5'
typeNames[0x36] = 'FIFO'; // '6'
typeNames[0x37] = 'ContiguousFile'; // '7'
typeNames[TYPE_PAX_GLOBAL] = 'GlobalExtendedHeader'; // 'g'
typeNames[TYPE_PAX] = 'ExtendedHeader'; // 'x'
typeNames[0x41] = 'SolarisACL'; // 'A'
typeNames[0x44] = 'GNUDumpDir'; // 'D'
typeNames[0x49] = 'Inode'; // 'I'
typeNames[TYPE_GNU_LONG_LINK] = 'NextFileHasLongLinkpath'; // 'K'
typeNames[TYPE_GNU_LONG_PATH] = 'NextFileHasLongPath'; // 'L'
typeNames[0x4d] = 'ContinuationFile'; // 'M'
typeNames[0x4e] = 'OldGnuLongPath'; // 'N'
typeNames[0x53] = 'SparseFile'; // 'S'
typeNames[0x56] = 'TapeVolumeHeader'; // 'V'
typeNames[TYPE_OLD_PAX] = 'OldExtendedHeader'; // 'X'

// Result codes of verifyChecksum().
const BLOCK_OK = 1;
const BLOCK_ZERO = 0;
const BLOCK_INVALID = -1;

// A Date for a number of seconds since the epoch, or null when it is not
// representable: headers are untrusted, and an invalid Date must never reach
// the file system calls.
function toDate(seconds) {
  const date = new Date(seconds * 1000);
  return NumberIsNaN(DatePrototypeGetTime(date)) ? null : date;
}

// The last string read from a field. User and group names are mostly the same
// from one header to the next: comparing bytes is cheaper than making a
// string.
class StringCache {
  constructor(size) {
    this.bytes = new Uint8Array(size);
    this.length = -1;
    this.value = '';
  }

  read(buf, off, max) {
    const bytes = this.bytes;
    const len = this.length;
    let i = 0;
    while (i < len && buf[off + i] === bytes[i]) i++;
    if (i === len && (len === max || buf[off + len] === 0)) {
      return this.value;
    }
    const value = readString(buf, off, max);
    let n = 0;
    while (n < max && buf[off + n] !== 0) {
      bytes[n] = buf[off + n];
      n++;
    }
    this.length = n;
    this.value = value;
    return value;
  }
}

// State kept from one header to the next, by each parser (so that none keeps
// a buffer alive): an Int32Array over the last ArrayBuffer seen, to sum
// header bytes four at a time (sources mostly reuse a few buffers), and the
// last user and group names.
class HeaderCache {
  constructor() {
    this.of = null;
    this.words = null;
    this.uname = new StringCache(UNAME_LEN);
    this.gname = new StringCache(UNAME_LEN);
    // Where blocks that are not 4-byte aligned are copied to be summed.
    this.scratch = Buffer.allocUnsafeSlow(BLOCK_SIZE);
    this.scratchWords = new Int32Array(this.scratch.buffer, 0, BLOCK_SIZE >>> 2);
  }

  get(ab) {
    if (ab !== this.of) {
      this.words = new Int32Array(ab, 0, ab.byteLength >>> 2);
      this.of = ab;
    }
    return this.words;
  }
}

// Sum of the bytes of the 128 words at `base` of `w`. Bytes are added in
// pairs of 16-bit lanes ("SIMD within a register"): 128 words of 4 bytes
// cannot overflow a lane. The result does not depend on the byte order.
function sumWords(w, base) {
  let a = 0;
  let b = 0;
  const end = base + 128;
  for (let i = base; i < end; i += 4) {
    const x = w[i];
    const y = w[i + 1];
    const z = w[i + 2];
    const t = w[i + 3];
    a = (a + (x & 0x00ff00ff) + (y & 0x00ff00ff) + (z & 0x00ff00ff) + (t & 0x00ff00ff)) | 0;
    b = (b + ((x >>> 8) & 0x00ff00ff) + ((y >>> 8) & 0x00ff00ff) +
         ((z >>> 8) & 0x00ff00ff) + ((t >>> 8) & 0x00ff00ff)) | 0;
  }
  return (a & 0xffff) + (a >>> 16) + (b & 0xffff) + (b >>> 16);
}

// Sum of the 512 bytes at `off`.
function sumBlock(buf, off, cache) {
  const start = buf.byteOffset + off;
  if ((start & 3) === 0) return sumWords(cache.get(buf.buffer), start >>> 2);
  // Not aligned (chunks from arbitrary streams): copying is cheaper than
  // summing bytes one by one.
  buf.copy(cache.scratch, 0, off, off + BLOCK_SIZE);
  return sumWords(cache.scratchWords, 0);
}

// Checks the header checksum. The checksum field itself counts as if it were
// filled with spaces. Some old implementations used signed bytes, which are
// accepted too.
function verifyChecksum(buf, off, cache) {
  let sum = sumBlock(buf, off, cache);
  if (sum === 0) {
    return BLOCK_ZERO;
  }
  const end = off + BLOCK_SIZE;

  const cs = off + CHKSUM;
  let field = 0;
  for (let i = cs; i < cs + 8; i++) {
    field += buf[i];
  }
  sum = sum - field + 8 * 0x20;

  const expected = readOctal(buf, cs, 8);
  if (expected === sum) {
    return BLOCK_OK;
  }

  // Signed variant.
  let signed = 0;
  for (let i = off; i < end; i++) {
    const b = buf[i];
    signed += b > 127 ? b - 256 : b;
  }
  for (let i = cs; i < cs + 8; i++) {
    const b = buf[i];
    signed -= b > 127 ? b - 256 : b;
  }
  signed += 8 * 0x20;
  return expected === signed ? BLOCK_OK : BLOCK_INVALID;
}

// The type flag of a header block.
function readTypeflag(buf, off) {
  return buf[off + TYPEFLAG];
}

// The size field of a header block. A negative size is no size.
function readSize(buf, off) {
  const size = readOctal(buf, off + SIZE, 12);
  return size < 0 ? 0 : size;
}

// Reads a numeric field: octal ASCII, or GNU base-256 when the high bit of
// the first byte is set.
//
// Readers that disagree on a size disagree on where the next header is, so
// malformed fields are read exactly as node-tar reads them: leading white
// space is skipped, a sign is accepted, and the number ends at the first
// byte that is not an octal digit. A field without digits is zero.
function readOctal(buf, off, len) {
  const first = buf[off];
  if (first & 0x80) {
    return readBase256(buf, off, len);
  }
  const end = off + len;
  let i = off;
  while (i < end) {
    const c = buf[i];
    if (c !== 0x20 && (c < 0x09 || c > 0x0d)) break;
    i++;
  }
  let negative = false;
  if (i < end && (buf[i] === 0x2d || buf[i] === 0x2b)) {
    negative = buf[i] === 0x2d;
    i++;
  }
  let n = 0;
  while (i < end) {
    const c = buf[i];
    if (c < 0x30 || c > 0x37) break;
    n = n * 8 + (c - 0x30);
    i++;
  }
  return negative ? -n : n;
}

// GNU base-256: 0x80 prefix for positive values, 0xff for negative ones
// (two's complement over the whole field).
function readBase256(buf, off, len) {
  const end = off + len;
  if (buf[off] === 0xff) {
    // Negative: invert and add one.
    let n = 0;
    for (let i = off; i < end; i++) {
      n = n * 256 + (0xff - buf[i]);
    }
    return -(n + 1);
  }
  let n = buf[off] & 0x7f;
  for (let i = off + 1; i < end; i++) {
    n = n * 256 + buf[i];
  }
  return n;
}

// Reads a NUL-terminated (or field-length) string. ASCII-only strings take the
// faster latin1 path; anything else is decoded as UTF-8.
function readString(buf, off, len) {
  const max = off + len;
  let end = off;
  let high = 0;
  while (end < max) {
    const c = buf[end];
    if (c === 0) break;
    high |= c;
    end++;
  }
  if (end === off) {
    return '';
  }
  return (high & 0x80) === 0 ? buf.latin1Slice(off, end) : buf.utf8Slice(off, end);
}

// Decodes a verified header block into `entry`. Pax/GNU overrides are applied
// later by the parser. Returns whether the name field ends with a slash,
// which is how archives without a directory type mark directories.
function decodeHeader(buf, off, entry, cache) {
  const flag = buf[off + TYPEFLAG];
  entry.type = typeNames[flag];
  entry.mode = readOctal(buf, off + MODE, 8);
  entry.uid = readOctal(buf, off + UID, 8);
  entry.gid = readOctal(buf, off + GID, 8);
  entry.size = readSize(buf, off);
  entry.mtime = toDate(readOctal(buf, off + MTIME, 12));
  entry.linkpath = buf[off + LINKNAME] === 0 ? '' : readString(buf, off + LINKNAME, 100);

  // "ustar\0" + "00" is POSIX, "ustar  \0" is GNU, anything else is v7.
  const m = off + MAGIC;
  let format = FORMAT_V7;
  if (buf[m] === 0x75 && buf[m + 1] === 0x73 && buf[m + 2] === 0x74 &&
      buf[m + 3] === 0x61 && buf[m + 4] === 0x72) {
    format = buf[m + 5] === 0 ? FORMAT_USTAR : FORMAT_GNU;
  }

  let path = readString(buf, off + NAME, NAME_LEN);
  const slash = path !== '' && StringPrototypeCharCodeAt(path, path.length - 1) === 0x2f;
  if (format !== FORMAT_V7) {
    entry.uname = cache.uname.read(buf, off + UNAME, UNAME_LEN);
    entry.gname = cache.gname.read(buf, off + GNAME, UNAME_LEN);
    // Only devices have device numbers.
    if (flag === 0x33 || flag === 0x34) {
      entry.devmajor = readOctal(buf, off + DEVMAJOR, 8);
      entry.devminor = readOctal(buf, off + DEVMINOR, 8);
    }
    if (format === FORMAT_USTAR) {
      if (buf[off + PREFIX] !== 0) {
        const prefix = readString(buf, off + PREFIX, PREFIX_LEN);
        path = `${prefix}/${path}`;
      }
    } else {
      // GNU stores access and change time where ustar has the prefix.
      if (buf[off + GNU_ATIME] !== 0) {
        entry.atime = toDate(readOctal(buf, off + GNU_ATIME, 12));
      }
      if (buf[off + GNU_CTIME] !== 0) {
        entry.ctime = toDate(readOctal(buf, off + GNU_CTIME, 12));
      }
    }
  }
  entry.path = path;
  return slash;
}

module.exports = {
  BLOCK_SIZE,
  BLOCK_OK,
  BLOCK_ZERO,
  BLOCK_INVALID,
  TYPE_PAX,
  TYPE_PAX_GLOBAL,
  TYPE_GNU_LONG_PATH,
  TYPE_GNU_LONG_LINK,
  TYPE_OLD_PAX,
  HeaderCache,
  decodeHeader,
  readOctal,
  readSize,
  readString,
  readTypeflag,
  toDate,
  verifyChecksum,
};
