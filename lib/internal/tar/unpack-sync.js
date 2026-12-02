'use strict';

// Synchronous extraction.

const {
  SafeSet,
  StringPrototypeStartsWith,
} = primordials;

const fs = require('fs');
const { parentOf } = require('internal/tar/paths');
const {
  CREATE_FLAGS,
  KIND_DIR,
  KIND_FILE,
  KIND_LINK,
  KIND_SYMLINK,
  DeferredDir,
  UnpackBase,
  isEntryNewer,
  throughSymlink,
  unsafeEntry,
} = require('internal/tar/unpack-common');

// Where link() follows a symbolic link given as its target.
const followsLinks = process.platform !== 'linux';

class UnpackSync extends UnpackBase {
  constructor(options) {
    super(options);
    fs.mkdirSync(this.cwd, { __proto__: null, recursive: true });
    // Directories known to be real directories (not symlinks).
    this.dirs = new SafeSet([this.cwd]);
    // Directories made as parents of other entries, with the default mode.
    this.madeImplicit = new SafeSet();
    this.deferred = [];
    this.fd = -1;
    this.current = null;
  }

  // Parser callback. Returns true when the body must be delivered.
  onentry(entry) {
    const plan = this.plan(entry);
    if (plan === null) return false;
    try {
      switch (plan.kind) {
        case KIND_FILE:
          return this.#openFile(plan);
        case KIND_DIR:
          this.#makeDir(plan);
          return false;
        case KIND_SYMLINK:
          this.#symlink(plan);
          return false;
        case KIND_LINK:
          this.#link(plan);
          return false;
      }
    } catch (err) {
      this.#error(err, entry);
    }
    return false;
  }

  ondata(chunk) {
    const fd = this.fd;
    if (fd < 0) return;
    try {
      const len = chunk.length;
      let off = fs.writeSync(fd, chunk, 0, len);
      while (off < len) {
        off += fs.writeSync(fd, chunk, off, len - off);
      }
    } catch (err) {
      this.#closeCurrent();
      this.#error(err, this.current);
    }
  }

  onentryend(entry) {
    const fd = this.fd;
    if (fd < 0) return;
    this.fd = -1;
    const o = this.o;
    try {
      if (!o.noMtime && entry.mtime !== null) {
        fs.futimesSync(fd, this.atime(entry), entry.mtime);
      }
      const owner = this.owner(entry);
      if (owner !== null) {
        fs.fchownSync(fd, owner[0], owner[1]);
      }
      if (o.chmod) {
        fs.fchmodSync(fd, this.fileMode(entry) & ~o.umask);
      }
    } catch (err) {
      this.#error(err, entry);
    } finally {
      fs.closeSync(fd);
    }
  }

  // Applies deferred directory attributes. Call after the last entry.
  finish() {
    this.#closeCurrent();
    const o = this.o;
    const list = this.deferred;
    this.deferred = [];
    // Deepest first: a mode can forbid access to children.
    for (let i = list.length - 1; i >= 0; i--) {
      const d = list[i];
      try {
        const owner = this.owner(d.entry);
        if (owner !== null) {
          fs.chownSync(d.abs, owner[0], owner[1]);
        }
        if (!o.noMtime && d.entry.mtime !== null) {
          fs.utimesSync(d.abs, this.atime(d.entry), d.entry.mtime);
        }
        if (d.mode !== -1) {
          fs.chmodSync(d.abs, d.mode);
        }
      } catch (err) {
        this.#error(err, d.entry);
      }
    }
  }

  // Releases resources after a failure.
  abort() {
    this.#closeCurrent();
  }

  #closeCurrent() {
    if (this.fd >= 0) {
      const fd = this.fd;
      this.fd = -1;
      try {
        fs.closeSync(fd);
      } catch {
        // Nothing more can be done with it.
      }
    }
  }

  #error(err, entry) {
    this.entryError(err, entry);
    if (this.fatal !== null) {
      throw this.fatal;
    }
  }

  #openFile(plan) {
    const { abs, entry } = plan;
    const parent = parentOf(abs);
    if (!this.dirs.has(parent)) {
      this.#ensureDir(parent, entry);
    }
    this.#evict(abs);
    const mode = this.fileMode(entry);
    let fd;
    try {
      fd = fs.openSync(abs, CREATE_FLAGS, mode);
    } catch (err) {
      if (err.code === 'ENOENT') {
        // A cached parent was removed under us.
        this.#evict(parent);
        this.#ensureDir(parent, entry);
        fd = fs.openSync(abs, CREATE_FLAGS, mode);
      } else if (err.code === 'EEXIST') {
        if (!this.#replace(abs, entry)) return false;
        fd = fs.openSync(abs, CREATE_FLAGS, mode);
      } else {
        throw err;
      }
    }
    this.fd = fd;
    this.current = entry;
    return true;
  }

  // Removes an existing path that an entry replaces. Returns false when the
  // existing path must be kept.
  #replace(abs, entry) {
    const o = this.o;
    if (o.keep) return false;
    const st = fs.lstatSync(abs);
    if (o.newer && !isEntryNewer(entry, st)) return false;
    if (st.isDirectory()) {
      fs.rmdirSync(abs);
      this.#evict(abs);
    } else {
      fs.unlinkSync(abs);
    }
    return true;
  }

  #makeDir(plan) {
    const { abs, entry } = plan;
    let mode;
    if (!this.dirs.has(abs)) {
      const parent = parentOf(abs);
      if (!this.dirs.has(parent)) {
        this.#ensureDir(parent, entry);
      }
      this.#mkdir(abs, this.dirMode(entry), true, entry);
      this.dirs.add(abs);
      mode = this.dirFinalMode(entry);
    } else {
      mode = this.madeImplicit.has(abs) ? this.implicitDirFinalMode(entry) : this.dirFinalMode(entry);
    }
    if (mode !== -1 || !this.o.noMtime || this.owner(entry) !== null) {
      this.deferred[this.deferred.length] = new DeferredDir(abs, entry, mode);
    }
  }

  #symlink(plan) {
    const { abs, entry } = plan;
    const parent = parentOf(abs);
    if (!this.dirs.has(parent)) {
      this.#ensureDir(parent, entry);
    }
    this.#evict(abs);
    try {
      fs.symlinkSync(entry.linkpath, abs);
    } catch (err) {
      if (err.code !== 'EEXIST') throw err;
      if (!this.#replace(abs, entry)) return;
      fs.symlinkSync(entry.linkpath, abs);
    }
    const owner = this.owner(entry);
    if (owner !== null) {
      fs.lchownSync(abs, owner[0], owner[1]);
    }
    if (!this.o.noMtime && entry.mtime !== null) {
      fs.lutimesSync(abs, this.atime(entry), entry.mtime);
    }
  }

  #link(plan) {
    const { abs, entry, linkAbs } = plan;
    const parent = parentOf(abs);
    if (!this.dirs.has(parent)) {
      this.#ensureDir(parent, entry);
    }
    if (!this.o.preservePaths) {
      this.#verifyDir(parentOf(linkAbs), entry);
      if (followsLinks && fs.lstatSync(linkAbs).isSymbolicLink()) {
        throw throughSymlink(linkAbs, entry);
      }
    }
    this.#evict(abs);
    try {
      fs.linkSync(linkAbs, abs);
    } catch (err) {
      if (err.code !== 'EEXIST') throw err;
      if (!this.#replace(abs, entry)) return;
      fs.linkSync(linkAbs, abs);
    }
  }

  // mkdir -p, refusing to go through symlinks.
  #ensureDir(dir, entry) {
    if (this.dirs.has(dir)) return;
    const parent = parentOf(dir);
    if (parent !== dir && !this.dirs.has(parent)) {
      this.#ensureDir(parent, entry);
    }
    if (this.#mkdir(dir, this.o.dmode, false, entry)) {
      this.madeImplicit.add(dir);
    }
    this.dirs.add(dir);
  }

  // Checks that `dir` and its parents are real directories.
  #verifyDir(dir, entry) {
    if (this.dirs.has(dir)) return;
    const parent = parentOf(dir);
    if (parent !== dir) this.#verifyDir(parent, entry);
    const st = fs.lstatSync(dir);
    if (st.isSymbolicLink()) throw throughSymlink(dir, entry);
    if (!st.isDirectory()) throw unsafeEntry(`'${dir}' is not a directory`, entry);
    this.dirs.add(dir);
  }

  // Creates one directory. `leaf` is true for the directory of a Directory
  // entry, which replaces whatever is in its place. Returns true when the
  // directory was made.
  #mkdir(dir, mode, leaf, entry) {
    try {
      fs.mkdirSync(dir, mode);
      return true;
    } catch (err) {
      if (err.code !== 'EEXIST') throw err;
    }
    const st = fs.lstatSync(dir);
    if (st.isDirectory()) return false;
    if (st.isSymbolicLink() && !leaf) {
      if (this.o.preservePaths && fs.statSync(dir).isDirectory()) return false;
      throw throughSymlink(dir, entry);
    }
    fs.unlinkSync(dir);
    fs.mkdirSync(dir, mode);
    return true;
  }

  // Forgets `abs` and everything under it as known directories.
  #evict(abs) {
    if (!this.dirs.has(abs)) return;
    const prefix = `${abs}/`;
    this.dirs.forEach((d) => {
      if (d === abs || StringPrototypeStartsWith(d, prefix)) this.dirs.delete(d);
    });
  }
}

module.exports = {
  UnpackSync,
};
