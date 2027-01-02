'use strict';

const {
  ArrayPrototypeSlice,
} = primordials;

const { pipeline } = require('internal/streams/pipeline');
const Duplex = require('internal/streams/duplex');
const { destroyer } = require('internal/streams/destroy');
const {
  isNodeStream,
  isReadable,
  isWritable,
  isWebStream,
  isTransformStream,
  isWritableStream,
  isReadableStream,
} = require('internal/streams/utils');
const {
  AbortError,
  codes: {
    ERR_INVALID_ARG_VALUE,
    ERR_MISSING_ARGS,
    ERR_STREAM_PREMATURE_CLOSE,
  },
} = require('internal/errors');
const { eos } = require('internal/streams/end-of-stream');

module.exports = function compose(...streams) {
  if (streams.length === 0) {
    throw new ERR_MISSING_ARGS('streams');
  }

  if (streams.length === 1) {
    return Duplex.from(streams[0]);
  }

  const orgStreams = ArrayPrototypeSlice(streams);

  if (typeof streams[0] === 'function') {
    streams[0] = Duplex.from(streams[0]);
  }

  if (typeof streams[streams.length - 1] === 'function') {
    const idx = streams.length - 1;
    streams[idx] = Duplex.from(streams[idx]);
  }

  for (let n = 0; n < streams.length; ++n) {
    if (!isNodeStream(streams[n]) && !isWebStream(streams[n])) {
      // TODO(ronag): Add checks for non streams.
      continue;
    }
    if (
      n < streams.length - 1 &&
      !(
        isReadable(streams[n]) ||
        isReadableStream(streams[n]) ||
        isTransformStream(streams[n])
      )
    ) {
      throw new ERR_INVALID_ARG_VALUE(
        `streams[${n}]`,
        orgStreams[n],
        'must be readable',
      );
    }
    if (
      n > 0 &&
      !(
        isWritable(streams[n]) ||
        isWritableStream(streams[n]) ||
        isTransformStream(streams[n])
      )
    ) {
      throw new ERR_INVALID_ARG_VALUE(
        `streams[${n}]`,
        orgStreams[n],
        'must be writable',
      );
    }
  }

  let ondrain;
  let onfinish;
  let onclose;
  let d;

  // State of the writable side of the head, which the inner pipeline does not
  // watch, and of the tail.
  let headPending = false;
  let headClosed = false;
  let headError = null;
  let tailPending = true;

  function onfinished(err) {
    const cb = onclose;
    onclose = null;

    if (cb) {
      cb(err);
    } else if (err) {
      d.destroy(err);
    } else if (!readable && !writable) {
      d.destroy();
    } else {
      completeWrite();
    }
  }

  // Calls the pending callback of write() or final(), if there is nothing left
  // that it has to wait for.
  function completeWrite() {
    // Until the inner pipeline is done, it is the one that reports errors.
    const done = onclose === null;

    if (ondrain && headClosed && (done || !headError)) {
      const cb = ondrain;
      ondrain = null;
      cb(headError);
    } else if (onfinish && done && !headPending && !tailPending) {
      const cb = onfinish;
      onfinish = null;
      cb(headError);
    }
  }

  const head = streams[0];
  const tail = pipeline(streams, onfinished);

  const writable = !!(
    isWritable(head) ||
    isWritableStream(head) ||
    isTransformStream(head)
  );
  const readable = !!(
    isReadable(tail) ||
    isReadableStream(tail) ||
    isTransformStream(tail)
  );

  // TODO(ronag): Avoid double buffering.
  // Implement Writable/Readable/Duplex traits.
  // See, https://github.com/nodejs/node/pull/33515.
  d = new Duplex({
    // TODO (ronag): highWaterMark?
    writableObjectMode: !!head?.writableObjectMode,
    readableObjectMode: !!tail?.readableObjectMode,
    writable,
    readable,
  });

  if (writable) {
    if (isNodeStream(head)) {
      d._write = function(chunk, encoding, callback) {
        if (headClosed) {
          callback(headError || new ERR_STREAM_PREMATURE_CLOSE());
        } else if (head.write(chunk, encoding)) {
          callback();
        } else {
          ondrain = callback;
        }
      };

      d._final = function(callback) {
        onfinish = callback;
        head.end();
        completeWrite();
      };

      // A function is allowed to return before it has read all of its input.
      if (typeof orgStreams[0] !== 'function') {
        headPending = true;
        eos(head, { readable: false }, (err) => {
          headPending = false;
          headClosed = true;
          headError = err || null;
          completeWrite();
        });
      }

      head.on('drain', function() {
        if (ondrain) {
          const cb = ondrain;
          ondrain = null;
          cb();
        }
      });
    } else if (isWebStream(head)) {
      const writable = isTransformStream(head) ? head.writable : head;
      const writer = writable.getWriter();

      d._write = async function(chunk, encoding, callback) {
        try {
          await writer.ready;
          writer.write(chunk).catch(() => {});
          callback();
        } catch (err) {
          callback(err);
        }
      };

      d._final = async function(callback) {
        try {
          await writer.ready;
          writer.close().catch(() => {});
          onfinish = callback;
          completeWrite();
        } catch (err) {
          callback(err);
        }
      };
    }

    const toRead = isTransformStream(tail) ? tail.readable : tail;

    eos(toRead, (err) => {
      if (!err) {
        tailPending = false;
        completeWrite();
      } else if (onclose === null) {
        // The inner pipeline was done before, it does not report this error.
        d.destroy(err);
      }
    });
  }

  if (readable) {
    if (isNodeStream(tail)) {
      d._read = function() {
        tail.resume();
      };

      tail.on('data', function(chunk) {
        if (!d.push(chunk)) {
          tail.pause();
        }
      });

      tail.on('end', function() {
        d.push(null);
      });

      tail.on('error', function(err) {
        if (!d.destroyed) {
          d.destroy(err);
        }
      });
    } else if (isWebStream(tail)) {
      const readable = isTransformStream(tail) ? tail.readable : tail;
      const reader = readable.getReader();
      d._read = async function() {
        while (true) {
          try {
            const { value, done } = await reader.read();

            if (done) {
              d.push(null);
              return;
            }

            if (!d.push(value)) {
              return;
            }
          } catch {
            return;
          }
        }
      };
    }
  }

  d._destroy = function(err, callback) {
    const reason = err;
    if (!err && onclose !== null) {
      err = new AbortError();
    }

    ondrain = null;
    onfinish = null;

    if (isNodeStream(tail)) {
      destroyer(tail, err);
    }

    if (onclose === null) {
      callback(err);
    } else {
      // The inner streams can still complete without an error.
      onclose = (er) => callback(er || reason);
    }
  };

  return d;
};
