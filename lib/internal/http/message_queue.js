'use strict';

// Number of removed entries after which the array is compacted, provided that
// they also make up half of it.
const kCompactThreshold = 64;

// FIFO queue of the requests or responses of a server connection.
//
// Connections rarely have more than one of them, so the first entry is stored
// in the queue itself, and there is only an array while there are more.
// Entries are removed from that array by moving an index: shift() on a large
// array has to move all the entries that remain.
class MessageQueue {
  constructor() {
    this.first = undefined;
    this.rest = undefined;
    // Index in `rest` of the entry that follows `first`. There always is one if
    // `rest` is not undefined.
    this.index = 0;
  }

  get length() {
    if (this.rest !== undefined)
      return this.rest.length - this.index + 1;
    return this.first === undefined ? 0 : 1;
  }

  get last() {
    return this.rest === undefined ? this.first : this.rest[this.rest.length - 1];
  }

  push(message) {
    if (this.first === undefined) {
      this.first = message;
    } else if (this.rest === undefined) {
      this.rest = [message];
    } else {
      this.rest.push(message);
    }
  }

  shift() {
    const message = this.first;
    const rest = this.rest;
    if (rest === undefined) {
      this.first = undefined;
      return message;
    }

    this.first = rest[this.index];
    // Do not keep the message alive.
    rest[this.index++] = undefined;
    if (this.index === rest.length) {
      this.rest = undefined;
      this.index = 0;
    } else if (this.index >= kCompactThreshold &&
               this.index * 2 >= rest.length) {
      this.rest = rest.slice(this.index);
      this.index = 0;
    }
    return message;
  }
}

module.exports = { MessageQueue };
