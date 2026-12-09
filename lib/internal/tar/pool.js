'use strict';

// A pool of large buffers, recycled once every view of them is released.
//
// Fresh multi-megabyte buffers are expensive: the kernel maps their pages on
// first touch, and the GC must track them. The readers take buffers from
// here; each pending write of a view holds a reference to its buffer; a
// buffer goes back to the pool when the reader and every write are done with
// it.

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  SafeMap,
} = primordials;

const { Buffer } = require('buffer');

class Slot {
  constructor(buf) {
    this.buf = buf;
    this.refs = 0;
  }
}

class BufferPool {
  constructor(size, max = 64) {
    this.size = size;
    this.max = max;
    this.free = [];
    // ArrayBuffer -> Slot, for the buffers in use.
    this.used = new SafeMap();
  }

  // A buffer, held by the caller until release().
  get() {
    const buf = ArrayPrototypePop(this.free) ?? Buffer.allocUnsafeSlow(this.size);
    let slot = this.used.get(buf.buffer);
    if (slot === undefined) {
      slot = new Slot(buf);
      this.used.set(buf.buffer, slot);
    }
    slot.refs = 1;
    return buf;
  }

  // Takes a reference on the buffer behind `view`, if it is pooled.
  ref(view) {
    const slot = this.used.get(view.buffer);
    if (slot !== undefined) slot.refs++;
  }

  // Drops a reference taken by get() or ref().
  release(view) {
    const slot = this.used.get(view.buffer);
    if (slot === undefined) return;
    if (--slot.refs === 0) {
      if (this.free.length < this.max) {
        ArrayPrototypePush(this.free, slot.buf);
      } else {
        this.used.delete(view.buffer);
      }
    }
  }
}

module.exports = {
  BufferPool,
};
