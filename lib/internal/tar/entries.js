'use strict';

// Pull-based reading: an async iterator of entries, each with its body.
//
//   for await (const entry of tarEntries('x.tar')) {
//     const data = await entry.body.buffer();
//   }
//
// A body must be read before moving to the next entry; what is left of it is
// skipped.

const {
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  SymbolAsyncIterator,
} = primordials;

const {
  codes: {
    ERR_INVALID_STATE,
  },
} = require('internal/errors');
const { Buffer } = require('buffer');
const { Parser } = require('internal/tar/parser');
const { feedFile, feedInput } = require('internal/tar/source');

const HIGH_WATER_MARK = 8 * 1024 * 1024;

const ITEM_ENTRY = 0;
const ITEM_DATA = 1;
const ITEM_END = 2;
const ITEM_NONE = -1;

// A body smaller than this share of the buffer it is a view of is copied by
// buffer(), so that keeping it does not keep the whole buffer.
const COPY_RATIO = 4;

class Reader {
  constructor(source, isFile, options) {
    this.source = source;
    this.isFile = isFile;
    this.options = options;
    // Pairs of (item type, value).
    this.queue = [];
    this.head = 0;
    this.queuedBytes = 0;
    this.finished = false;
    this.error = null;
    this.notify = null;
    this.resume = null;
    this.stopped = false;
    this.value = undefined;
    this.parser = null;
    // The entry whose body the parser is delivering.
    this.delivering = null;
  }

  start() {
    const options = this.options;
    const filter = options.filter;
    this.parser = new Parser({
      __proto__: null,
      strict: options.strict,
      maxMetaSize: options.maxMetaSize,
      onwarn: options.onwarn,
      onentry: (entry) => {
        if (filter !== undefined && !filter(entry.path, entry)) return false;
        this.delivering = entry;
        this.#push(ITEM_ENTRY, entry);
        return true;
      },
      ondata: (chunk) => {
        this.queuedBytes += chunk.length;
        this.#push(ITEM_DATA, chunk);
      },
      onentryend: () => {
        this.delivering = null;
        this.#push(ITEM_END, null);
      },
    });
    const so = {
      __proto__: null,
      compression: options.compression,
      file: this.isFile && typeof this.source === 'string' ? this.source : undefined,
      // Bodies that are skipped while they are read are jumped over.
      seek: true,
      wait: () => this.#wait(),
    };
    const done = this.isFile ? feedFile(this.source, this.parser, so) : feedInput(this.source, this.parser, so);
    PromisePrototypeThen(done, () => {
      this.finished = true;
      this.#wake();
    }, (err) => {
      if (!this.stopped) this.error = err;
      this.finished = true;
      this.#wake();
    });
  }

  #push(type, value) {
    ArrayPrototypePush(this.queue, type, value);
    this.#wake();
  }

  #wake() {
    if (this.notify !== null) {
      const fn = this.notify;
      this.notify = null;
      fn();
    }
  }

  #wait() {
    if (this.stopped) return PromiseReject(new ERR_INVALID_STATE('The iterator was closed'));
    if (this.queuedBytes < HIGH_WATER_MARK) return null;
    return new Promise((resolve) => {
      this.resume = resolve;
    });
  }

  // Takes the next queued item: returns its type (its value is in
  // `this.value`), or ITEM_NONE when the queue is empty.
  take() {
    if (this.head === this.queue.length) return ITEM_NONE;
    const queue = this.queue;
    const type = queue[this.head];
    this.value = queue[this.head + 1];
    queue[this.head + 1] = undefined;
    this.head += 2;
    if (this.head > 2048 && this.head * 2 > queue.length) {
      this.queue = ArrayPrototypeSlice(queue, this.head);
      this.head = 0;
    }
    if (type === ITEM_DATA) {
      this.queuedBytes -= this.value.length;
      if (this.resume !== null && this.queuedBytes < HIGH_WATER_MARK / 2) {
        const fn = this.resume;
        this.resume = null;
        fn();
      }
    }
    return type;
  }

  // A promise for when an item is queued or the producer is done, or null
  // when there is no need to wait.
  available() {
    if (this.head < this.queue.length || this.finished) return null;
    return new Promise((resolve) => {
      this.notify = resolve;
    });
  }

  // The next item's type (ITEM_NONE at the end), waiting if needed.
  async next() {
    for (;;) {
      const type = this.take();
      if (type !== ITEM_NONE) return type;
      if (this.finished) {
        if (this.error !== null) throw this.error;
        return ITEM_NONE;
      }
      await this.available();
    }
  }

  stop() {
    this.stopped = true;
    if (this.resume !== null) {
      const fn = this.resume;
      this.resume = null;
      fn();
    }
  }
}

let isBodyDone;
let isUnreadBody;

class TarEntryBody {
  #reader;
  #entry;
  #done;
  #locked = false;

  constructor(reader, entry) {
    this.#reader = reader;
    this.#entry = entry;
    this.#done = entry.size === 0;
  }

  static {
    // Whether the body was read or skipped to its end.
    isBodyDone = (body) => body.#done;
    // Whether `value` is a body that still has content to read.
    isUnreadBody = (value) => value !== null && typeof value === 'object' && #done in value && !value.#done;
  }

  #lock() {
    if (this.#locked) throw new ERR_INVALID_STATE('The body was already read');
    this.#locked = true;
  }

  async *[SymbolAsyncIterator]() {
    this.#lock();
    const reader = this.#reader;
    while (!this.#done) {
      const type = await reader.next();
      if (type === ITEM_DATA) {
        yield reader.value;
      } else {
        this.#done = true;
      }
    }
  }

  // The whole body in one Buffer.
  async buffer() {
    this.#lock();
    const reader = this.#reader;
    let first = null;
    let chunks = null;
    let length = 0;
    while (!this.#done) {
      const type = await reader.next();
      if (type !== ITEM_DATA) {
        this.#done = true;
        break;
      }
      const chunk = reader.value;
      length += chunk.length;
      if (first === null) {
        first = chunk;
      } else {
        chunks ??= [first];
        ArrayPrototypePush(chunks, chunk);
      }
    }
    if (chunks !== null) return Buffer.concat(chunks, length);
    if (first === null) return Buffer.alloc(0);
    // A view of a small part of a larger buffer: copied, so that keeping the
    // body does not keep the rest.
    return first.length * COPY_RATIO < first.buffer.byteLength ? Buffer.from(first) : first;
  }

  async text(encoding = 'utf8') {
    return (await this.buffer()).toString(encoding);
  }

  // Skips the rest of the body.
  async skip() {
    this.#locked = true;
    const reader = this.#reader;
    while (!this.#done) {
      const type = reader.take();
      if (type === ITEM_DATA) continue;
      if (type !== ITEM_NONE) {
        this.#done = true;
      } else if (reader.finished) {
        if (reader.error !== null) throw reader.error;
        this.#done = true;
      } else if (reader.delivering === this.#entry && reader.parser.skipBody()) {
        // The rest of the body is not read yet: the parser drops it.
        reader.delivering = null;
        this.#done = true;
      } else {
        await reader.available();
      }
    }
  }
}

function tarEntries(source, isFile, options) {
  const reader = new Reader(source, isFile, options);
  let started = false;
  let closed = false;
  let body = null;
  return {
    async next() {
      if (closed) return { __proto__: null, value: undefined, done: true };
      if (!started) {
        started = true;
        reader.start();
      }
      if (body !== null && !isBodyDone(body)) await body.skip();
      body = null;
      for (;;) {
        const type = await reader.next();
        if (type === ITEM_NONE) {
          closed = true;
          return { __proto__: null, value: undefined, done: true };
        }
        if (type === ITEM_ENTRY) {
          const entry = reader.value;
          body = new TarEntryBody(reader, entry);
          entry.body = body;
          return { __proto__: null, value: entry, done: false };
        }
      }
    },
    async return() {
      closed = true;
      if (started) reader.stop();
      return { __proto__: null, value: undefined, done: true };
    },
    [SymbolAsyncIterator]() {
      return this;
    },
  };
}

module.exports = {
  isUnreadBody,
  tarEntries,
};
