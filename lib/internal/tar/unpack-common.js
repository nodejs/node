'use strict';

// What sync and async extraction share: options, warnings and the decision of
// what to do with each entry.

const {
  Date,
  DatePrototypeGetTime,
  NumberIsInteger,
  StringPrototypeIndexOf,
} = primordials;

const {
  codes: {
    ERR_TAR_UNSAFE_ENTRY,
    ERR_TAR_UNSUPPORTED_FEATURE,
  },
} = require('internal/errors');
const { constants: { O_CREAT, O_EXCL, O_WRONLY } } = require('fs');
const { SKIP, join, normalizeCwd, sanitize } = require('internal/tar/paths');

const KIND_FILE = 1;
const KIND_DIR = 2;
const KIND_SYMLINK = 3;
const KIND_LINK = 4;

// O_EXCL makes open() fail on any existing path, symlinks included, so a file
// is never written through a pre-existing link.
const CREATE_FLAGS = O_CREAT | O_EXCL | O_WRONLY;

const DEFAULT_MAX_DEPTH = 1024;
const MAX_ID = 2 ** 32 - 2;

function isValidId(id) {
  return NumberIsInteger(id) && id >= 0 && id <= MAX_ID;
}

function makeOptions(options) {
  const isRoot = typeof process.getuid === 'function' && process.getuid() === 0;
  return {
    __proto__: null,
    cwd: normalizeCwd(options.cwd ?? process.cwd()),
    strip: options.strip ?? 0,
    filter: options.filter ?? null,
    onentry: options.onentry ?? null,
    onwarn: options.onwarn ?? null,
    strict: options.strict === true,
    preservePaths: options.preservePaths === true,
    keep: options.keep === true,
    newer: options.newer === true,
    noMtime: options.noMtime === true,
    preserveOwner: options.preserveOwner ?? isRoot,
    uid: options.uid ?? null,
    gid: options.gid ?? null,
    chmod: options.chmod === true,
    umask: options.umask ?? process.umask(),
    fmode: options.fmode ?? 0o666,
    dmode: options.dmode ?? 0o777,
    maxDepth: options.maxDepth ?? DEFAULT_MAX_DEPTH,
    now: new Date(),
  };
}

class Plan {
  constructor(kind, entry, abs, linkAbs) {
    this.kind = kind;
    this.entry = entry;
    this.abs = abs;
    this.linkAbs = linkAbs;
  }
}

function unsafeEntry(message, entry) {
  const err = new ERR_TAR_UNSAFE_ENTRY(message);
  err.path = entry.path;
  return err;
}

function throughSymlink(symlink, entry) {
  return unsafeEntry(`cannot extract through symbolic link '${symlink}'`, entry);
}

// Base class with the per-entry decision logic.
class UnpackBase {
  constructor(options) {
    this.o = makeOptions(options);
    this.cwd = this.o.cwd;
    this.fatal = null;
  }

  // Reports a recoverable problem: thrown when strict (unless it is only
  // informative), passed to onwarn() otherwise.
  warn(err, entry, info = false) {
    const o = this.o;
    if (o.strict && !info) {
      throw err;
    }
    if (o.onwarn !== null) {
      o.onwarn(err, entry);
    }
  }

  // Reports a file system error for an entry: a warning, or fatal when
  // strict.
  entryError(err, entry) {
    if (this.o.strict) {
      this.fatal ??= err;
      return;
    }
    if (this.o.onwarn !== null) {
      // This runs in file system callbacks: what onwarn() throws stops the
      // extraction, like what it throws from warn().
      try {
        this.o.onwarn(err, entry);
      } catch (err) {
        this.fatal ??= err;
      }
    }
  }

  // Decides what to do with an entry. Returns a Plan, or null to skip.
  plan(entry) {
    const o = this.o;
    if (o.filter !== null && !o.filter(entry.path, entry)) {
      return null;
    }
    if (o.onentry !== null) {
      o.onentry(entry);
    }

    let kind;
    switch (entry.type) {
      case 'File':
      case 'ContiguousFile':
        kind = KIND_FILE;
        break;
      case 'Directory':
      case 'GNUDumpDir':
        kind = KIND_DIR;
        break;
      case 'SymbolicLink':
        kind = KIND_SYMLINK;
        break;
      case 'Link':
        kind = KIND_LINK;
        break;
      default: {
        const err = new ERR_TAR_UNSUPPORTED_FEATURE(`entry type '${entry.type}'`);
        err.path = entry.path;
        this.warn(err, entry);
        return null;
      }
    }

    const warn = (message, info) => this.warn(unsafeEntry(message, entry), entry, info);
    const rel = sanitize(entry.path, o.strip, o.preservePaths, o.maxDepth, warn);
    if (rel === SKIP) {
      return null;
    }
    const abs = join(this.cwd, rel);
    if (abs === this.cwd && kind !== KIND_DIR) {
      warn('it would replace the extraction directory', false);
      return null;
    }

    let linkAbs = null;
    if (kind === KIND_LINK) {
      const lrel = sanitize(entry.linkpath, o.strip, o.preservePaths, o.maxDepth, warn);
      if (lrel === SKIP || lrel === '') {
        if (lrel === '') warn('invalid hard link target', false);
        return null;
      }
      linkAbs = join(this.cwd, lrel);
    } else if (kind === KIND_SYMLINK &&
               (entry.linkpath === '' || StringPrototypeIndexOf(entry.linkpath, '\0') !== -1)) {
      warn('invalid symbolic link target', false);
      return null;
    }
    return new Plan(kind, entry, abs, linkAbs);
  }

  fileMode(entry) {
    return (entry.mode & 0o7777) || this.o.fmode;
  }

  dirMode(entry) {
    // Owner rwx is needed to fill the directory; the real mode is set at the
    // end when it lacks them.
    return ((entry.mode & 0o7777) || this.o.dmode) | 0o700;
  }

  // The deferred mode of a directory, or -1 when mkdir already set it.
  dirFinalMode(entry) {
    const mode = (entry.mode & 0o7777) || this.o.dmode;
    if (this.o.chmod || (mode & 0o700) !== 0o700) {
      return mode & ~this.o.umask;
    }
    return -1;
  }

  // The deferred mode of a directory that was made before its entry, with the
  // default mode.
  implicitDirFinalMode(entry) {
    const mode = ((entry.mode & 0o7777) || this.o.dmode) & ~this.o.umask;
    return mode === (this.o.dmode & ~this.o.umask) ? -1 : mode;
  }

  // The [uid, gid] to give to an entry, or null to leave the owner alone.
  // Identifiers come from untrusted headers: the ones that the file system
  // calls would not accept are ignored.
  owner(entry) {
    const o = this.o;
    let uid;
    let gid;
    if (o.uid !== null || o.gid !== null) {
      uid = o.uid ?? entry.uid;
      gid = o.gid ?? entry.gid;
    } else if (o.preserveOwner) {
      uid = entry.uid;
      gid = entry.gid;
    } else {
      return null;
    }
    return isValidId(uid) && isValidId(gid) ? [uid, gid] : null;
  }

  atime(entry) {
    return entry.atime ?? this.o.now;
  }
}

function isEntryNewer(entry, st) {
  return entry.mtime !== null && DatePrototypeGetTime(entry.mtime) > st.mtimeMs;
}

class DeferredDir {
  constructor(abs, entry, mode) {
    this.abs = abs;
    this.entry = entry;
    this.mode = mode;
  }
}

module.exports = {
  CREATE_FLAGS,
  DEFAULT_MAX_DEPTH,
  KIND_DIR,
  KIND_FILE,
  KIND_LINK,
  KIND_SYMLINK,
  DeferredDir,
  UnpackBase,
  isEntryNewer,
  throughSymlink,
  unsafeEntry,
};
