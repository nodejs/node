'use strict';

// Asynchronous extraction.
//
// Entries are turned into jobs that run concurrently on the libuv thread
// pool. Ordering is kept where it matters:
//  - a job waits for the previous job on the same path;
//  - a job waits for its parent directory;
//  - a directory is only (re)created after the jobs on its path, so a symlink
//    extracted in place of a directory is detected before anything is written
//    below it.
// The number of open files is bounded (`jobs`), and so is the amount of data
// buffered in memory, through wait().

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  ArrayPrototypeShift,
  ArrayPrototypeSlice,
  MathMin,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  SafeMap,
  SafePromiseAllReturnVoid,
  SafeSet,
  StringPrototypeStartsWith,
} = primordials;

const fs = require('fs');
const { BLOCK_SIZE } = require('internal/tar/header');
const { truncatedArchive } = require('internal/tar/parser');
const { parentOf } = require('internal/tar/paths');
const { BufferPool } = require('internal/tar/pool');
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

const DEFAULT_JOBS = 64;
const HIGH_WATER_MARK = 32 * 1024 * 1024;
const LOW_WATER_MARK = 4 * 1024 * 1024;
const MAX_PENDING_JOBS = 4096;
// Files at least this large are copied by their own job when the archive is
// a file, see CopyJob.
const COPY_MIN_SIZE = 1024 * 1024;
const COPY_JOBS = 8;
const COPY_CHUNK_SIZE = 2 * 1024 * 1024;
const CHUNK_SIZE = 1024 * 1024;
// Smaller parts of a body are buffered up to this size before writing.
const FLUSH_SIZE = 512 * 1024;

function lstat(path) {
  return new Promise((resolve, reject) => {
    fs.lstat(path, (err, st) => (err ? reject(err) : resolve(st)));
  });
}

function stat(path) {
  return new Promise((resolve, reject) => {
    fs.stat(path, (err, st) => (err ? reject(err) : resolve(st)));
  });
}

function mkdir(path, mode) {
  return new Promise((resolve, reject) => {
    fs.mkdir(path, mode, (err) => (err ? reject(err) : resolve()));
  });
}

function unlink(path) {
  return new Promise((resolve, reject) => {
    fs.unlink(path, (err) => (err ? reject(err) : resolve()));
  });
}

function chown(path, uid, gid) {
  return new Promise((resolve, reject) => {
    fs.chown(path, uid, gid, (err) => (err ? reject(err) : resolve()));
  });
}

function utimes(path, atime, mtime) {
  return new Promise((resolve, reject) => {
    fs.utimes(path, atime, mtime, (err) => (err ? reject(err) : resolve()));
  });
}

function chmod(path, mode) {
  return new Promise((resolve, reject) => {
    fs.chmod(path, mode, (err) => (err ? reject(err) : resolve()));
  });
}

class Job {
  constructor(u, plan) {
    this.u = u;
    this.plan = plan;
    this.done = false;
    this.error = null;
    // Outstanding dependencies, plus one held by schedule().
    this.deps = 1;
    this.waiters = null;
  }

  hold() {
    this.deps++;
  }

  release(err) {
    if (err && this.error === null) this.error = err;
    if (--this.deps === 0) {
      if (this.error !== null) {
        this.fail(this.error);
        return;
      }
      // Paths and attributes come from the archive: the file system calls
      // may refuse them synchronously.
      try {
        this.start();
      } catch (err) {
        this.fail(err);
      }
    }
  }

  fail(err) {
    this.finish(err);
  }

  // Calls fn when the job is done.
  whenDone(fn) {
    if (this.done) {
      fn();
    } else if (this.waiters === null) {
      this.waiters = [fn];
    } else {
      ArrayPrototypePush(this.waiters, fn);
    }
  }

  promise() {
    return new Promise((resolve) => this.whenDone(resolve));
  }

  finish(err) {
    if (this.done) return;
    this.done = true;
    const u = this.u;
    if (err) u.entryError(err, this.plan.entry);
    const abs = this.plan.abs;
    if (u.busy.get(abs) === this) u.busy.delete(abs);
    const waiters = this.waiters;
    if (waiters !== null) {
      this.waiters = null;
      for (let i = 0; i < waiters.length; i++) waiters[i]();
    }
    u.jobDone();
  }

  // Removes what is at the path of this job, when the job may replace it.
  // Calls back with true to go on, false to keep what is there.
  replace(cb) {
    const u = this.u;
    const o = u.o;
    const { abs, entry } = this.plan;
    if (o.keep) return cb(null, false);
    fs.lstat(abs, (err, st) => {
      if (err) return cb(err.code === 'ENOENT' ? null : err, err.code === 'ENOENT');
      if (o.newer && !isEntryNewer(entry, st)) return cb(null, false);
      if (st.isDirectory()) {
        u.evict(abs);
        fs.rmdir(abs, (err) => cb(err, !err));
      } else {
        fs.unlink(abs, (err) => cb(err && err.code !== 'ENOENT' ? err : null, true));
      }
    });
  }
}

class FileJob extends Job {
  constructor(u, plan) {
    super(u, plan);
    this.fd = -1;
    this.chunks = [];
    this.bytes = 0;
    this.position = 0;
    this.writing = false;
    this.ended = false;
    this.discard = false;
    this.retried = false;
    this.slot = false;
  }

  start() {
    this.u.acquire(this);
  }

  // Called by the unpacker when a file descriptor slot is free.
  open() {
    try {
      fs.open(this.plan.abs, CREATE_FLAGS, this.u.fileMode(this.plan.entry), (err, fd) => this.#onopen(err, fd));
    } catch (err) {
      this.fail(err);
    }
  }

  #onopen(err, fd) {
    if (err) {
      if (!this.retried && err.code === 'EEXIST') {
        this.retried = true;
        this.replace((err, go) => {
          if (err) return this.fail(err);
          if (!go) return this.fail(null);
          this.open();
        });
        return;
      }
      if (!this.retried && err.code === 'ENOENT') {
        // The parent directory went away: make it again.
        this.retried = true;
        const u = this.u;
        const parent = parentOf(this.plan.abs);
        u.evict(parent);
        PromisePrototypeThen(u.ensureDir(parent, this.plan.entry), () => this.open(), (err) => this.fail(err));
        return;
      }
      this.fail(err);
      return;
    }
    this.fd = fd;
    this.opened();
  }

  opened() {
    if (this.chunks.length > 0 && (this.ended || this.bytes >= FLUSH_SIZE)) {
      this.#flush();
    } else if (this.ended) {
      this.finalize();
    }
  }

  push(chunk) {
    if (this.discard) return;
    const u = this.u;
    u.pool.ref(chunk);
    ArrayPrototypePush(this.chunks, chunk);
    this.bytes += chunk.length;
    u.buffered += chunk.length;
    // Small pieces of a large body are written together.
    if (this.fd >= 0 && !this.writing && this.bytes >= FLUSH_SIZE) {
      this.#flush();
    }
  }

  end() {
    this.ended = true;
    if (this.discard) {
      if (this.fd < 0 && !this.writing) this.finish(this.error);
      return;
    }
    if (this.fd >= 0 && !this.writing) {
      if (this.chunks.length > 0) this.#flush();
      else this.finalize();
    }
  }

  #flush() {
    this.writing = true;
    const chunks = this.chunks;
    const bytes = this.bytes;
    this.chunks = [];
    this.bytes = 0;
    const cb = (err, written) => this.#onwrite(err, written, chunks, bytes);
    if (chunks.length === 1) {
      fs.write(this.fd, chunks[0], 0, bytes, this.position, cb);
    } else {
      fs.writev(this.fd, chunks, this.position, cb);
    }
  }

  #onwrite(err, written, chunks, bytes) {
    this.writing = false;
    const u = this.u;
    const pool = u.pool;
    if (err) {
      u.buffered -= bytes;
      for (let i = 0; i < chunks.length; i++) pool.release(chunks[i]);
      this.fail(err);
      u.checkDrain();
      return;
    }
    this.position += written;
    if (written < bytes) {
      // Short write: put the rest back in front of the queue.
      let skip = written;
      const rest = [];
      for (let i = 0; i < chunks.length; i++) {
        const c = chunks[i];
        if (skip >= c.length) {
          skip -= c.length;
          pool.release(c);
        } else {
          ArrayPrototypePush(rest, skip > 0 ? c.subarray(skip) : c);
          skip = 0;
        }
      }
      u.buffered -= written;
      for (let i = 0; i < this.chunks.length; i++) ArrayPrototypePush(rest, this.chunks[i]);
      this.chunks = rest;
      this.bytes += bytes - written;
    } else {
      u.buffered -= bytes;
      for (let i = 0; i < chunks.length; i++) pool.release(chunks[i]);
    }
    if (this.discard) {
      // Failed while writing: fail() left the descriptor to us.
      this.fail(null);
    } else if (this.chunks.length > 0 && (this.ended || this.bytes >= FLUSH_SIZE)) {
      this.#flush();
    } else if (this.ended) {
      this.finalize();
    }
    u.checkDrain();
  }

  finalize() {
    const u = this.u;
    const o = u.o;
    const entry = this.plan.entry;
    const fd = this.fd;
    const owner = u.owner(entry);
    const close = (err) => {
      this.fd = -1;
      fs.close(fd, (err2) => {
        this.releaseSlot();
        this.finish(err || err2);
      });
    };
    const chmod = (err) => {
      if (err || !o.chmod) return close(err);
      fs.fchmod(fd, u.fileMode(entry) & ~o.umask, close);
    };
    const chown = (err) => {
      if (err || owner === null) return chmod(err);
      fs.fchown(fd, owner[0], owner[1], chmod);
    };
    if (!o.noMtime && entry.mtime !== null) {
      fs.futimes(fd, u.atime(entry), entry.mtime, chown);
    } else {
      chown(null);
    }
  }

  // Stops writing: the rest of the body is dropped.
  fail(err) {
    const u = this.u;
    this.discard = true;
    if (this.chunks.length > 0) {
      u.buffered -= this.bytes;
      for (let i = 0; i < this.chunks.length; i++) u.pool.release(this.chunks[i]);
      this.bytes = 0;
      this.chunks = [];
      u.checkDrain();
    }
    if (err) this.error ??= err;
    // A write in flight still uses the descriptor: its callback comes back
    // here.
    if (this.writing) return;
    if (this.fd >= 0) {
      const fd = this.fd;
      this.fd = -1;
      fs.close(fd, () => {
        this.releaseSlot();
        if (this.ended) this.finish(this.error);
      });
      return;
    }
    this.releaseSlot();
    if (this.ended) this.finish(this.error);
  }

  releaseSlot() {
    if (this.slot) {
      this.slot = false;
      this.u.releaseSlot();
    }
  }
}

// A file whose body is copied straight from the archive file, by the job
// itself, while the parser jumps over it. Large files are extracted this way,
// in parallel. Two buffers: the next read runs during the write.
class CopyJob extends FileJob {
  constructor(u, plan, srcFd) {
    super(u, plan);
    this.srcFd = srcFd;
    this.srcPos = plan.entry.offset + BLOCK_SIZE;
    this.toRead = plan.entry.size;
    this.toWrite = plan.entry.size;
    this.ended = true;
    this.free = null;
    this.filled = [];
    this.reading = false;
    this.copying = false;
    this.stopped = false;
  }

  opened() {
    this.u.copySlots.acquire(() => {
      const pool = this.u.copyPool;
      this.free = [pool.get(), pool.get()];
      this.#readNext();
    });
  }

  #readNext() {
    if (this.stopped || this.toRead === 0 || this.reading || this.free.length === 0) return;
    const buf = ArrayPrototypePop(this.free);
    const len = MathMin(buf.length, this.toRead);
    const pos = this.srcPos;
    this.toRead -= len;
    this.srcPos += len;
    this.reading = true;
    fs.read(this.srcFd, buf, 0, len, pos, (err, n) => {
      this.reading = false;
      if (!err && n !== len) {
        err = truncatedArchive(pos + n, this.plan.entry.path);
      }
      if (this.stopped || err) {
        this.#drop(buf);
        return this.#stop(err);
      }
      ArrayPrototypePush(this.filled, buf, n);
      this.#writeNext();
      this.#readNext();
    });
  }

  #writeNext() {
    if (this.stopped || this.copying || this.filled.length === 0) return;
    const buf = ArrayPrototypeShift(this.filled);
    const n = ArrayPrototypeShift(this.filled);
    this.copying = true;
    this.#write(buf, 0, n);
  }

  #write(buf, off, n) {
    fs.write(this.fd, buf, off, n, this.position, (err, w) => {
      if (this.stopped || err) {
        this.copying = false;
        this.#drop(buf);
        return this.#stop(err);
      }
      this.position += w;
      if (w < n) return this.#write(buf, off + w, n - w);
      this.copying = false;
      this.toWrite -= off + n;
      ArrayPrototypePush(this.free, buf);
      if (this.toWrite === 0) {
        this.#release();
        this.finalize();
        return;
      }
      this.#writeNext();
      this.#readNext();
    });
  }

  #drop(buf) {
    this.u.copyPool.release(buf);
  }

  // Gives back the buffers and the copy slot, once nothing is in flight.
  #release() {
    if (this.free === null) return;
    const pool = this.u.copyPool;
    for (let i = 0; i < this.free.length; i++) pool.release(this.free[i]);
    for (let i = 0; i < this.filled.length; i += 2) pool.release(this.filled[i]);
    this.free = null;
    this.filled = [];
    this.u.copySlots.release();
  }

  #stop(err) {
    if (!this.stopped) {
      this.stopped = true;
      this.error = err ?? this.error;
    }
    if (this.reading || this.copying) return;
    this.#release();
    this.fail(this.error);
  }
}

class Semaphore {
  constructor(max) {
    this.max = max;
    this.active = 0;
    this.queue = [];
    this.head = 0;
  }

  acquire(fn) {
    if (this.active < this.max) {
      this.active++;
      fn();
    } else {
      ArrayPrototypePush(this.queue, fn);
    }
  }

  release() {
    if (this.head < this.queue.length) {
      const fn = this.queue[this.head];
      this.queue[this.head++] = undefined;
      if (this.head > 1024 && this.head * 2 > this.queue.length) {
        this.queue = ArrayPrototypeSlice(this.queue, this.head);
        this.head = 0;
      }
      fn();
    } else {
      this.active--;
    }
  }
}

class DirJob extends Job {
  start() {
    const u = this.u;
    const { abs, entry } = this.plan;
    PromisePrototypeThen(u.ensureDir(abs, entry, u.dirMode(entry), true), () => {
      const mode = u.madeImplicit.has(abs) ? u.implicitDirFinalMode(entry) : u.dirFinalMode(entry);
      if (mode !== -1 || !u.o.noMtime || u.owner(entry) !== null) {
        ArrayPrototypePush(u.deferred, new DeferredDir(abs, entry, mode));
      }
      this.finish(null);
    }, (err) => this.finish(err));
  }
}

class SymlinkJob extends Job {
  start() {
    const { abs, entry } = this.plan;
    const make = (retry) => {
      fs.symlink(entry.linkpath, abs, (err) => {
        if (err) {
          if (retry && err.code === 'EEXIST') {
            return this.replace((err, go) => {
              if (err) return this.finish(err);
              if (!go) return this.finish(null);
              make(false);
            });
          }
          return this.finish(err);
        }
        const u = this.u;
        const times = (err) => {
          if (err || u.o.noMtime || entry.mtime === null) return this.finish(err);
          fs.lutimes(abs, u.atime(entry), entry.mtime, (err) => this.finish(err));
        };
        const owner = u.owner(entry);
        if (owner === null) return times(null);
        fs.lchown(abs, owner[0], owner[1], times);
      });
    };
    make(true);
  }
}

class LinkJob extends Job {
  start() {
    const u = this.u;
    const { abs, entry, linkAbs } = this.plan;
    const make = (retry) => {
      fs.link(linkAbs, abs, (err) => {
        if (err) {
          if (retry && err.code === 'EEXIST') {
            return this.replace((err, go) => {
              if (err) return this.finish(err);
              if (!go) return this.finish(null);
              make(false);
            });
          }
          return this.finish(err);
        }
        this.finish(null);
      });
    };
    if (u.o.preservePaths) return make(true);
    const verified = PromisePrototypeThen(u.verifyDir(parentOf(linkAbs), entry), async () => {
      if (followsLinks && (await lstat(linkAbs)).isSymbolicLink()) {
        throw throughSymlink(linkAbs, entry);
      }
    });
    PromisePrototypeThen(verified, () => make(true), (err) => this.finish(err));
  }
}

class Unpack extends UnpackBase {
  constructor(options) {
    super(options);
    // abs -> true (a real directory), or a promise while it is made.
    this.dirs = new SafeMap();
    // Directories made as parents of other entries, not from their own entry
    // (yet): their mode is the default one.
    this.madeImplicit = new SafeSet();
    // abs -> the last job on that path, while it runs.
    this.busy = new SafeMap();
    this.deferred = [];
    this.pending = 0;
    this.buffered = 0;
    this.maxOpen = options.jobs ?? DEFAULT_JOBS;
    // Data waiting to be written, past which the reader waits. More lets the
    // writes of consecutive files overlap.
    this.highWaterMark = options.highWaterMark ?? HIGH_WATER_MARK;
    this.lowWaterMark = MathMin(LOW_WATER_MARK, this.highWaterMark / 4);
    this.slots = 0;
    this.slotQueue = [];
    this.slotHead = 0;
    this.current = null;
    this.drain = null;
    this.drainResolve = null;
    this.idle = null;
    this.idleResolve = null;
    this.ready = null;
    this.pool = new BufferPool(CHUNK_SIZE);
    this.copySlots = new Semaphore(COPY_JOBS);
    this.copyPool = new BufferPool(COPY_CHUNK_SIZE, COPY_JOBS * 2);
    // The archive file descriptor, when bodies can be read from it.
    this.source = -1;
  }

  // Lets large file bodies be read from the uncompressed archive `fd`.
  setSource(fd) {
    this.source = fd;
  }

  // Makes the extraction directory. Must be awaited before parsing.
  init() {
    this.ready ??= new Promise((resolve, reject) => {
      fs.mkdir(this.cwd, { __proto__: null, recursive: true }, (err) => {
        if (err) return reject(err);
        this.dirs.set(this.cwd, true);
        resolve();
      });
    });
    return this.ready;
  }

  // Parser callbacks.

  onentry(entry) {
    if (this.fatal !== null) return false;
    const plan = this.plan(entry);
    if (plan === null) return false;
    switch (plan.kind) {
      case KIND_FILE: {
        if (this.source !== -1 && entry.size >= COPY_MIN_SIZE) {
          this.#schedule(new CopyJob(this, plan, this.source));
          return false;
        }
        const job = new FileJob(this, plan);
        this.current = job;
        this.#schedule(job);
        return true;
      }
      case KIND_DIR:
        // Directories are ordered by ensureDir() itself, which must see the
        // directory right away so that later entries wait for it.
        this.pending++;
        new DirJob(this, plan).release(null);
        return false;
      case KIND_SYMLINK:
        this.#schedule(new SymlinkJob(this, plan));
        return false;
      case KIND_LINK:
        this.#schedule(new LinkJob(this, plan));
        return false;
    }
    return false;
  }

  ondata(chunk) {
    this.current.push(chunk);
  }

  onentryend() {
    const job = this.current;
    this.current = null;
    job.end();
  }

  #schedule(job) {
    this.pending++;
    const { abs, kind, linkAbs, entry } = job.plan;
    if (kind !== KIND_DIR) {
      // A directory still being made here (directories are not in `busy`):
      // let it be made first, or it would replace this entry.
      const making = this.dirs.get(abs);
      if (making !== undefined && making !== true) {
        job.hold();
        PromisePrototypeThen(making, () => job.release(null), () => job.release(null));
      }
      // Whatever was a known directory here is about to be replaced.
      this.evict(abs);
    }
    const prev = this.busy.get(abs);
    this.busy.set(abs, job);
    if (prev !== undefined && !prev.done) {
      job.hold();
      prev.whenDone(() => job.release(null));
    }
    const parent = parentOf(abs);
    if (this.dirs.get(parent) !== true) {
      job.hold();
      PromisePrototypeThen(this.ensureDir(parent, entry), () => job.release(null), (err) => job.release(err));
    }
    if (linkAbs !== null) {
      const target = this.busy.get(linkAbs);
      if (target !== undefined && !target.done && target !== job) {
        job.hold();
        target.whenDone(() => job.release(null));
      }
    }
    job.release(null);
  }

  // Directory creation, shared by all the jobs that need a directory.
  // `entry` is the entry that needs it.
  ensureDir(dir, entry, mode = this.o.dmode, leaf = false) {
    const known = this.dirs.get(dir);
    if (known !== undefined) {
      return known === true ? PromiseResolve() : known;
    }
    const parent = parentOf(dir);
    const steps = [];
    if (parent !== dir && this.dirs.get(parent) !== true) {
      ArrayPrototypePush(steps, this.ensureDir(parent, entry));
    }
    // Something else is being extracted at this path: let it finish, then
    // look at what it left there.
    const job = this.busy.get(dir);
    if (job !== undefined && !job.done && job.plan.kind !== KIND_DIR) {
      ArrayPrototypePush(steps, job.promise());
    }
    const made = steps.length === 0 ?
      this.#mkdir(dir, mode, leaf, entry) :
      PromisePrototypeThen(SafePromiseAllReturnVoid(steps), () => this.#mkdir(dir, mode, leaf, entry));
    const p = PromisePrototypeThen(made, () => {
      if (this.dirs.get(dir) === p) this.dirs.set(dir, true);
    }, (err) => {
      if (this.dirs.get(dir) === p) this.dirs.delete(dir);
      throw err;
    });
    // Every user of the directory handles the rejection too.
    PromisePrototypeThen(p, undefined, () => {});
    this.dirs.set(dir, p);
    return p;
  }

  async #mkdir(dir, mode, leaf, entry) {
    try {
      await mkdir(dir, mode);
      if (!leaf) this.madeImplicit.add(dir);
      return;
    } catch (err) {
      if (err.code !== 'EEXIST') throw err;
    }
    const st = await lstat(dir);
    if (st.isDirectory()) return;
    if (st.isSymbolicLink() && !leaf) {
      if (this.o.preservePaths && (await stat(dir)).isDirectory()) return;
      throw throughSymlink(dir, entry);
    }
    await unlink(dir);
    await mkdir(dir, mode);
  }

  // Checks that `dir` and its parents are real directories, without making
  // anything.
  async verifyDir(dir, entry) {
    const known = this.dirs.get(dir);
    if (known === true) return;
    if (known !== undefined) {
      await known;
      return;
    }
    const parent = parentOf(dir);
    if (parent !== dir) await this.verifyDir(parent, entry);
    const st = await lstat(dir);
    if (st.isSymbolicLink()) throw throughSymlink(dir, entry);
    if (!st.isDirectory()) throw unsafeEntry(`'${dir}' is not a directory`, entry);
  }

  // Forgets `abs` and everything under it as known directories.
  evict(abs) {
    if (!this.dirs.has(abs)) return;
    const prefix = `${abs}/`;
    this.dirs.forEach((_, d) => {
      if (d === abs || StringPrototypeStartsWith(d, prefix)) this.dirs.delete(d);
    });
  }

  // File descriptor slots.

  acquire(job) {
    if (this.slots < this.maxOpen) {
      this.slots++;
      job.slot = true;
      job.open();
    } else {
      ArrayPrototypePush(this.slotQueue, job);
    }
  }

  releaseSlot() {
    if (this.slotHead < this.slotQueue.length) {
      const next = this.slotQueue[this.slotHead];
      this.slotQueue[this.slotHead++] = undefined;
      if (this.slotHead > 1024 && this.slotHead * 2 > this.slotQueue.length) {
        this.slotQueue = ArrayPrototypeSlice(this.slotQueue, this.slotHead);
        this.slotHead = 0;
      }
      next.slot = true;
      next.open();
    } else {
      this.slots--;
    }
  }

  // Flow control.

  // A promise to await before feeding more data, or null.
  wait() {
    if (this.fatal !== null) return PromiseReject(this.fatal);
    if (this.buffered < this.highWaterMark && this.pending < MAX_PENDING_JOBS) return null;
    this.drain ??= new Promise((resolve) => {
      this.drainResolve = resolve;
    });
    return this.drain;
  }

  checkDrain() {
    if (this.drain !== null &&
        ((this.buffered < this.lowWaterMark && this.pending < MAX_PENDING_JOBS / 2) || this.fatal !== null)) {
      const resolve = this.drainResolve;
      this.drain = null;
      this.drainResolve = null;
      resolve();
    }
  }

  jobDone() {
    this.pending--;
    this.checkDrain();
    if (this.pending === 0 && this.idleResolve !== null) {
      const resolve = this.idleResolve;
      this.idle = null;
      this.idleResolve = null;
      resolve();
    }
  }

  async #idle() {
    while (this.pending > 0) {
      this.idle ??= new Promise((resolve) => {
        this.idleResolve = resolve;
      });
      await this.idle;
    }
  }

  // Waits for all the jobs, then applies deferred directory attributes.
  async finish() {
    await this.#idle();
    if (this.fatal !== null) throw this.fatal;

    const o = this.o;
    const list = this.deferred;
    this.deferred = [];
    // Owners and times can be set in any order.
    let i = 0;
    const worker = async () => {
      while (i < list.length) {
        const d = list[i++];
        try {
          const owner = this.owner(d.entry);
          if (owner !== null) await chown(d.abs, owner[0], owner[1]);
          if (!o.noMtime && d.entry.mtime !== null) await utimes(d.abs, this.atime(d.entry), d.entry.mtime);
        } catch (err) {
          this.entryError(err, d.entry);
        }
      }
    };
    const workers = [];
    for (let w = 0; w < MathMin(this.maxOpen, list.length); w++) ArrayPrototypePush(workers, worker());
    await SafePromiseAllReturnVoid(workers);
    // Modes last, deepest first: a mode can forbid access to children.
    for (let i = list.length - 1; i >= 0; i--) {
      const d = list[i];
      if (d.mode === -1) continue;
      try {
        await chmod(d.abs, d.mode);
      } catch (err) {
        this.entryError(err, d.entry);
      }
    }
    if (this.fatal !== null) throw this.fatal;
  }

  // Stops after a failure: waits for the running jobs.
  async abort() {
    if (this.current !== null) {
      const job = this.current;
      this.current = null;
      job.end();
    }
    await this.#idle();
  }
}

module.exports = {
  Unpack,
};
