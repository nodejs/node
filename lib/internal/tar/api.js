'use strict';

// The public functions: argument validation, and the wiring of a source, a
// parser and (for extraction) an unpacker.

const {
  ArrayPrototypePush,
  PromisePrototypeThen,
} = primordials;

const {
  parseFileMode,
  validateBoolean,
  validateFunction,
  validateInteger,
  validateNumber,
  validateObject,
  validateOneOf,
  validateString,
} = require('internal/validators');
const { kEmptyObject } = require('internal/util');
const { isURL, toPathIfFileURL } = require('internal/url');
const { Writable } = require('stream');
const { Parser, validateParserOptions } = require('internal/tar/parser');
const {
  Sink,
  closeFile,
  feedFd,
  feedFile,
  feedFileSync,
  feedInput,
  feedInputSync,
  openFile,
} = require('internal/tar/source');
const { tarEntries: createEntriesIterator } = require('internal/tar/entries');
const { Unpack } = require('internal/tar/unpack');
const { UnpackSync } = require('internal/tar/unpack-sync');

const kMaxId = 2 ** 32 - 2;
const kCompressions = [true, false, 'gzip', 'zstd', 'brotli'];

function validateCommonOptions(options) {
  validateObject(options, 'options');
  const { compression, filter, onentry } = options;
  if (compression !== undefined) validateOneOf(compression, 'options.compression', kCompressions);
  if (filter !== undefined) validateFunction(filter, 'options.filter');
  if (onentry !== undefined) validateFunction(onentry, 'options.onentry');
  // The options shared with TarParser.
  validateParserOptions({
    __proto__: null,
    onwarn: options.onwarn,
    strict: options.strict,
    maxMetaSize: options.maxMetaSize,
  });
}

function validateExtractOptions(options) {
  validateCommonOptions(options);
  const {
    strip, keep, newer, noMtime, preserveOwner, preservePaths, chmod,
    uid, gid, maxDepth, jobs, highWaterMark,
  } = options;
  if (strip !== undefined) validateInteger(strip, 'options.strip', 0);
  if (keep !== undefined) validateBoolean(keep, 'options.keep');
  if (newer !== undefined) validateBoolean(newer, 'options.newer');
  if (noMtime !== undefined) validateBoolean(noMtime, 'options.noMtime');
  if (preserveOwner !== undefined) validateBoolean(preserveOwner, 'options.preserveOwner');
  if (preservePaths !== undefined) validateBoolean(preservePaths, 'options.preservePaths');
  if (chmod !== undefined) validateBoolean(chmod, 'options.chmod');
  if (uid !== undefined) validateInteger(uid, 'options.uid', 0, kMaxId);
  if (gid !== undefined) validateInteger(gid, 'options.gid', 0, kMaxId);
  if (maxDepth !== undefined) validateNumber(maxDepth, 'options.maxDepth', 0);
  if (jobs !== undefined) validateInteger(jobs, 'options.jobs', 1);
  if (highWaterMark !== undefined) validateInteger(highWaterMark, 'options.highWaterMark', 0);

  let cwd = options.cwd;
  if (cwd !== undefined) {
    cwd = toPathIfFileURL(cwd);
    validateString(cwd, 'options.cwd');
  }
  // A copy: the modes are parsed, and later changes to `options` are not
  // seen.
  return {
    __proto__: null,
    cwd,
    compression: options.compression,
    filter: options.filter,
    onentry: options.onentry,
    onwarn: options.onwarn,
    strict: options.strict,
    maxMetaSize: options.maxMetaSize,
    strip,
    keep,
    newer,
    noMtime,
    preserveOwner,
    preservePaths,
    chmod,
    uid,
    gid,
    umask: options.umask === undefined ? undefined : parseFileMode(options.umask, 'options.umask'),
    fmode: options.fmode === undefined ? undefined : parseFileMode(options.fmode, 'options.fmode'),
    dmode: options.dmode === undefined ? undefined : parseFileMode(options.dmode, 'options.dmode'),
    maxDepth,
    jobs,
    highWaterMark,
  };
}

// A string or a URL is the path of an archive file; anything else is the
// archive itself.
function isFileSource(source) {
  return typeof source === 'string' || isURL(source);
}

function sourceOptions(options, file) {
  return {
    __proto__: null,
    compression: options.compression,
    // Brotli is detected from the file name.
    file: typeof file === 'string' ? file : undefined,
  };
}

function listCallbacks(options) {
  const { filter, onentry } = options;
  const entries = onentry === undefined ? [] : undefined;
  return {
    __proto__: null,
    entries,
    strict: options.strict,
    maxMetaSize: options.maxMetaSize,
    onwarn: options.onwarn,
    onentry(entry) {
      if (filter !== undefined && !filter(entry.path, entry)) return false;
      if (onentry !== undefined) onentry(entry);
      else ArrayPrototypePush(entries, entry);
      return false;
    },
  };
}

// Lists the entries of an archive. Resolves with the entries, or with
// undefined when `onentry` is given.
async function listTar(source, options = kEmptyObject) {
  validateCommonOptions(options);
  const callbacks = listCallbacks(options);
  const parser = new Parser(callbacks);
  if (isFileSource(source)) {
    const file = toPathIfFileURL(source);
    const so = sourceOptions(options, file);
    // Listing keeps no chunks: buffers can be reused right away, and bodies
    // are jumped over.
    so.reuse = true;
    so.seek = true;
    await feedFile(file, parser, so);
  } else {
    const so = sourceOptions(options);
    so.reuse = true;
    await feedInput(source, parser, so);
  }
  return callbacks.entries;
}

function listTarSync(source, options = kEmptyObject) {
  validateCommonOptions(options);
  const callbacks = listCallbacks(options);
  const parser = new Parser(callbacks);
  if (isFileSource(source)) {
    const file = toPathIfFileURL(source);
    const so = sourceOptions(options, file);
    so.seek = true;
    feedFileSync(file, parser, so);
  } else {
    feedInputSync(source, parser, sourceOptions(options));
  }
  return callbacks.entries;
}

function unpackParser(u, options) {
  return new Parser({
    __proto__: null,
    strict: options.strict,
    maxMetaSize: options.maxMetaSize,
    onentry: (entry) => u.onentry(entry),
    ondata: (chunk) => u.ondata(chunk),
    onentryend: (entry) => u.onentryend(entry),
    onwarn: (err) => u.warn(err, undefined),
  });
}

// Extracts an archive into `options.cwd`.
async function extractTar(source, options = kEmptyObject) {
  options = validateExtractOptions(options);
  const isFile = isFileSource(source);
  const file = isFile ? toPathIfFileURL(source) : undefined;
  const u = new Unpack(options);
  await u.init();
  const parser = unpackParser(u, options);
  const so = sourceOptions(options, file);
  so.wait = () => u.wait();
  so.pool = u.pool;

  let fd = -1;
  try {
    if (isFile) {
      fd = await openFile(file);
      so.seek = true;
      so.ondetect = (kind) => {
        // Uncompressed: bodies can be read in place. Large files are copied
        // by their own jobs, in parallel, while the parser jumps over them.
        if (kind === null) u.setSource(fd);
      };
      await feedFd(fd, parser, so);
    } else {
      await feedInput(source, parser, so);
    }
    await u.finish();
  } catch (err) {
    await u.abort();
    throw u.fatal ?? err;
  } finally {
    if (fd !== -1) await closeFile(fd);
  }
}

function extractTarSync(source, options = kEmptyObject) {
  options = validateExtractOptions(options);
  const u = new UnpackSync(options);
  const parser = unpackParser(u, options);
  try {
    if (isFileSource(source)) {
      const file = toPathIfFileURL(source);
      const so = sourceOptions(options, file);
      so.seek = true;
      feedFileSync(file, parser, so);
    } else {
      feedInputSync(source, parser, sourceOptions(options));
    }
    u.finish();
  } catch (err) {
    u.abort();
    throw err;
  }
}

// A Writable that extracts the archive written to it:
//   await pipeline(source, createTarExtractStream({ cwd }))
function createTarExtractStream(options = kEmptyObject) {
  options = validateExtractOptions(options);
  const u = new Unpack(options);
  const parser = unpackParser(u, options);
  const so = sourceOptions(options);
  so.wait = () => u.wait();
  so.pool = u.pool;
  const sink = new Sink(parser, so);

  return new Writable({
    __proto__: null,
    construct(cb) {
      PromisePrototypeThen(u.init(), () => cb(), cb);
    },
    write(chunk, encoding, cb) {
      let p;
      try {
        sink.write(chunk);
        p = sink.pause();
      } catch (err) {
        return cb(err);
      }
      if (p === null) cb();
      else PromisePrototypeThen(p, () => cb(), cb);
    },
    final(cb) {
      try {
        sink.end();
      } catch (err) {
        PromisePrototypeThen(u.abort(), () => cb(err), cb);
        return;
      }
      PromisePrototypeThen(u.finish(), () => cb(), cb);
    },
    destroy(err, cb) {
      sink.close();
      // Nothing is left to wait for after final(). Otherwise, the file being
      // written is closed, and the running jobs are waited for.
      PromisePrototypeThen(u.abort(), () => cb(err ? (u.fatal ?? err) : null), cb);
    },
  });
}

// An async iterator of the entries of an archive, each with its body.
function tarEntries(source, options = kEmptyObject) {
  validateCommonOptions(options);
  const isFile = isFileSource(source);
  if (isFile) source = toPathIfFileURL(source);
  return createEntriesIterator(source, isFile, {
    __proto__: null,
    compression: options.compression,
    filter: options.filter,
    onwarn: options.onwarn,
    strict: options.strict,
    maxMetaSize: options.maxMetaSize,
  });
}

module.exports = {
  createTarExtractStream,
  extractTar,
  extractTarSync,
  listTar,
  listTarSync,
  tarEntries,
};
