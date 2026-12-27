'use strict';

// A LIFO pool of reusable objects. The items are in `list[0]` to
// `list[size - 1]`. `size` is tracked separately, rather than using push() and
// pop(), so that user code that patches Array.prototype can not get at the
// pooled objects. The primordials for these are measurably slower here.
class FreeList {
  constructor(name, max, ctor) {
    this.name = name;
    this.ctor = ctor;
    this.max = max;
    this.list = [];
    this.size = 0;
  }

  alloc() {
    if (this.size > 0) {
      const index = --this.size;
      const obj = this.list[index];
      // Do not keep the object alive while it is in use.
      this.list[index] = undefined;
      return obj;
    }
    return this.ctor();
  }

  free(obj) {
    if (this.size < this.max) {
      this.list[this.size++] = obj;
      return true;
    }
    return false;
  }
}

module.exports = FreeList;
