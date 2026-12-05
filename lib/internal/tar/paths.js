'use strict';

// Path handling for extraction: stripping, sanitizing and joining.

const {
  ArrayPrototypeJoin,
  ArrayPrototypePop,
  ArrayPrototypePush,
  ArrayPrototypeShift,
  ArrayPrototypeSlice,
  RegExpPrototypeExec,
  StringPrototypeCharCodeAt,
  StringPrototypeEndsWith,
  StringPrototypeIndexOf,
  StringPrototypeLastIndexOf,
  StringPrototypeReplaceAll,
  StringPrototypeSlice,
  StringPrototypeSplit,
  StringPrototypeStartsWith,
} = primordials;

const { resolve } = require('path');

const isWindows = process.platform === 'win32';

// Anything that needs the slow path: absolute paths, empty, "." or ".."
// components, backslashes, drive letters.
const kNeedsNormalize = /(?:^|\/)\.{1,2}(?:\/|$)|\/\/|^\/|\\|^[a-zA-Z]:/;
const kDriveLetter = /^[a-zA-Z]:$/;
const kDriveRoot = /^[a-zA-Z]:\//;

function normalizeCwd(cwd) {
  let abs = resolve(cwd);
  if (isWindows) abs = StringPrototypeReplaceAll(abs, '\\', '/');
  if (abs.length > 1 && StringPrototypeEndsWith(abs, '/')) abs = StringPrototypeSlice(abs, 0, -1);
  return abs;
}

function parentOf(abs) {
  const i = StringPrototypeLastIndexOf(abs, '/');
  if (i <= 0) return '/';
  // Windows drive root: "C:/x" -> "C:/"
  if (i === 2 && StringPrototypeCharCodeAt(abs, 1) === 58) return StringPrototypeSlice(abs, 0, 3);
  return StringPrototypeSlice(abs, 0, i);
}

// Result of sanitize() when the entry must be skipped.
const SKIP = null;

// Turns an archive path into a clean relative path ('' is the root). Returns
// SKIP (null) when the path must not be extracted, after calling
// warn(message, info), unless the path is only stripped away.
function sanitize(path, strip, preservePaths, maxDepth, warn) {
  if (StringPrototypeIndexOf(path, '\0') !== -1) {
    warn('path contains a null byte', false);
    return SKIP;
  }
  if (isWindows) path = StringPrototypeReplaceAll(path, '\\', '/');

  if (strip === 0 && RegExpPrototypeExec(kNeedsNormalize, path) === null) {
    // Fast path: already clean, maybe with a trailing slash.
    const clean = StringPrototypeCharCodeAt(path, path.length - 1) === 47 ?
      StringPrototypeSlice(path, 0, -1) : path;
    if (maxDepth !== Infinity && depthOf(clean) > maxDepth) {
      warn(`path exceeds the maximum depth of ${maxDepth}`, false);
      return SKIP;
    }
    return clean;
  }

  let parts = StringPrototypeSplit(path, '/');
  if (strip > 0) {
    // Leading empty components of absolute paths count, like the other
    // components.
    if (parts.length <= strip) return SKIP;
    parts = ArrayPrototypeSlice(parts, strip);
  }

  if (!preservePaths) {
    // Absolute paths become relative.
    let absolute = false;
    if (parts.length > 0 && RegExpPrototypeExec(kDriveLetter, parts[0]) !== null) {
      ArrayPrototypeShift(parts);
      absolute = true;
    }
    while (parts.length > 0 && parts[0] === '') {
      ArrayPrototypeShift(parts);
      absolute = true;
    }
    if (absolute) {
      warn('absolute path made relative', true);
    }
  }

  const out = [];
  for (let i = 0; i < parts.length; i++) {
    const p = parts[i];
    if (p === '' || p === '.') continue;
    if (p === '..') {
      if (!preservePaths) {
        warn("path contains '..'", false);
        return SKIP;
      }
      if (out.length === 0 || out[out.length - 1] === '..') {
        ArrayPrototypePush(out, '..');
      } else {
        ArrayPrototypePop(out);
      }
      continue;
    }
    ArrayPrototypePush(out, p);
  }

  if (out.length > maxDepth) {
    warn(`path exceeds the maximum depth of ${maxDepth}`, false);
    return SKIP;
  }

  // With preservePaths, absolute paths stay absolute.
  if (preservePaths && strip === 0) {
    if (StringPrototypeCharCodeAt(path, 0) === 47) {
      return { __proto__: null, absolute: `/${ArrayPrototypeJoin(out, '/')}` };
    }
    if (RegExpPrototypeExec(kDriveRoot, path) !== null) {
      // The drive is the first component of `out`.
      return { __proto__: null, absolute: out.length === 1 ? `${out[0]}/` : ArrayPrototypeJoin(out, '/') };
    }
  }
  return ArrayPrototypeJoin(out, '/');
}

function depthOf(p) {
  if (p === '') return 0;
  let n = 1;
  let i = -1;
  while ((i = StringPrototypeIndexOf(p, '/', i + 1)) !== -1) n++;
  return n;
}

// Joins a sanitized path (string, or { absolute }) with the base dir.
function join(cwd, rel) {
  if (typeof rel !== 'string') return rel.absolute;
  if (rel === '') return cwd;
  if (StringPrototypeStartsWith(rel, '..')) return normalizeCwd(`${cwd}/${rel}`);
  return cwd === '/' ? `/${rel}` : `${cwd}/${rel}`;
}

module.exports = {
  SKIP,
  join,
  normalizeCwd,
  parentOf,
  sanitize,
};
