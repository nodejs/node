'use strict';

// Compares LinkedList with a plain Array and with a linked list of object
// nodes written inline, as applications often do.
// queue keeps `size` items and does a push() and a shift() per operation.
// remove removes an item from the middle and inserts a new item there,
// which for an Array is two splice() calls.
// lru moves a random item to the back, as an LRU cache does on a hit.
// iterate visits every item with for...of.
// The Array is given fewer operations when they take time proportional to
// size, since the result is reported per operation.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Array', 'ObjectList', 'LinkedList'],
  op: ['queue', 'remove', 'lru', 'iterate'],
  size: [16, 1024, 65536],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class Node {
  constructor(value) {
    this.value = value;
    this.prev = null;
    this.next = null;
  }
}

class ObjectList {
  constructor() {
    this.head = null;
    this.tail = null;
    this.size = 0;
  }

  push(value) {
    const node = new Node(value);
    if (this.tail === null) {
      this.head = node;
    } else {
      node.prev = this.tail;
      this.tail.next = node;
    }
    this.tail = node;
    this.size++;
    return node;
  }

  insertBefore(node, value) {
    const added = new Node(value);
    added.next = node;
    added.prev = node.prev;
    if (node.prev === null) this.head = added;
    else node.prev.next = added;
    node.prev = added;
    this.size++;
    return added;
  }

  remove(node) {
    if (node.prev === null) this.head = node.next;
    else node.prev.next = node.next;
    if (node.next === null) this.tail = node.prev;
    else node.next.prev = node.prev;
    node.prev = node.next = null;
    this.size--;
    return node.value;
  }

  shift() {
    return this.remove(this.head);
  }

  moveToBack(node) {
    if (node === this.tail) return;
    this.remove(node);
    node.prev = this.tail;
    this.tail.next = node;
    this.tail = node;
    this.size++;
  }

  *[Symbol.iterator]() {
    for (let node = this.head; node !== null; node = node.next) {
      yield node.value;
    }
  }
}

function main({ impl, op, size, n }) {
  const { LinkedList } = require('node:collections/linkedlist');
  const isArray = impl === 'Array';
  const list = isArray ? [] :
    impl === 'ObjectList' ? new ObjectList() : new LinkedList();
  const handles = [];
  for (let i = 0; i < size; i++) handles.push(list.push(i));
  const mask = size - 1;
  // Array operations here take time proportional to size, so do fewer.
  if (isArray && op !== 'iterate') {
    n = Math.max(1, Math.min(n, Math.floor(2e7 / size)));
  }
  let sum = 0;
  switch (op) {
    case 'queue':
      bench.start();
      for (let i = 0; i < n; i++) {
        list.push(i);
        sum += list.shift();
      }
      bench.end(n);
      break;
    case 'remove': {
      // Keep the handles of the items at the middle of the list.
      const middle = size >> 1;
      if (isArray) {
        bench.start();
        for (let i = 0; i < n; i++) {
          sum += list.splice(middle, 1)[0];
          list.splice(middle, 0, i);
        }
        bench.end(n);
      } else {
        let handle = handles[middle];
        const next = handles[middle + 1];
        bench.start();
        for (let i = 0; i < n; i++) {
          sum += list.remove(handle);
          handle = list.insertBefore(next, i);
        }
        bench.end(n);
      }
      break;
    }
    case 'lru':
      if (isArray) {
        bench.start();
        for (let i = 0; i < n; i++) {
          const index = list.indexOf((i * 7919) & mask);
          list.push(list.splice(index, 1)[0]);
        }
        bench.end(n);
        sum = list.length;
      } else {
        bench.start();
        for (let i = 0; i < n; i++) list.moveToBack(handles[(i * 7919) & mask]);
        bench.end(n);
        sum = list.size;
      }
      break;
    default: {
      const rounds = Math.max(1, Math.floor(n / size));
      bench.start();
      for (let r = 0; r < rounds; r++) {
        for (const value of list) sum += value;
      }
      bench.end(rounds * size);
    }
  }
  assert.ok(sum >= 0);
}
