'use strict';

// Compares PriorityQueue and Float64PriorityQueue with the priority queues
// that applications write today: a sorted Array (binary search, then
// splice() to insert, and pop() to remove the smallest item from the end),
// and a binary heap in an Array with a comparator. FifoPriorityQueue is a
// PriorityQueue with ties: 'fifo'.
// hold keeps `size` items and, per operation, pops the smallest item and
// pushes it back increased by a random amount (the classic "hold model" of an
// event or timer queue). pushPop does the same with one pushPop() call where
// the impl has one. heapify builds a queue from `size` items.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: [
    'SortedArray', 'ArrayHeap', 'PriorityQueue', 'FifoPriorityQueue',
    'Float64PriorityQueue',
  ],
  op: ['hold', 'pushPop', 'heapify'],
  size: [64, 8192],
  n: [2e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

const compare = (a, b) => a - b;

class SortedArray {
  array = [];
  get size() { return this.array.length; }
  push(value) {
    // Sorted in descending order, so that pop() takes the smallest item.
    const array = this.array;
    let low = 0;
    let high = array.length;
    while (low < high) {
      const mid = (low + high) >>> 1;
      if (array[mid] > value) low = mid + 1;
      else high = mid;
    }
    array.splice(low, 0, value);
  }
  pop() { return this.array.pop(); }
  pushPop(value) {
    this.push(value);
    return this.pop();
  }
  static from(values) {
    const queue = new SortedArray();
    queue.array = Array.from(values).sort((a, b) => b - a);
    return queue;
  }
}

class ArrayHeap {
  constructor(compare) { this.heap = []; this.compare = compare; }
  get size() { return this.heap.length; }
  push(value) {
    const heap = this.heap;
    heap.push(value);
    let i = heap.length - 1;
    while (i > 0) {
      const parent = (i - 1) >> 1;
      if (this.compare(heap[i], heap[parent]) >= 0) break;
      [heap[i], heap[parent]] = [heap[parent], heap[i]];
      i = parent;
    }
  }
  pop() {
    const heap = this.heap;
    const top = heap[0];
    const last = heap.pop();
    if (heap.length > 0) {
      heap[0] = last;
      this.down(0);
    }
    return top;
  }
  down(i) {
    const heap = this.heap;
    const length = heap.length;
    for (;;) {
      const left = 2 * i + 1;
      const right = left + 1;
      let smallest = i;
      if (left < length && this.compare(heap[left], heap[smallest]) < 0) {
        smallest = left;
      }
      if (right < length && this.compare(heap[right], heap[smallest]) < 0) {
        smallest = right;
      }
      if (smallest === i) return;
      [heap[i], heap[smallest]] = [heap[smallest], heap[i]];
      i = smallest;
    }
  }
  pushPop(value) {
    this.push(value);
    return this.pop();
  }
  static from(values, compare) {
    const queue = new ArrayHeap(compare);
    queue.heap = Array.from(values);
    for (let i = (queue.heap.length >> 1) - 1; i >= 0; i--) queue.down(i);
    return queue;
  }
}

function getClass(impl) {
  const { PriorityQueue, Float64PriorityQueue } =
    require('node:collections/heap');
  switch (impl) {
    case 'SortedArray': return SortedArray;
    case 'ArrayHeap': return ArrayHeap;
    case 'PriorityQueue':
    case 'FifoPriorityQueue': return PriorityQueue;
    default: return Float64PriorityQueue;
  }
}

function randomValues(count) {
  const values = new Float64Array(count);
  let seed = 42;
  for (let i = 0; i < count; i++) {
    seed = (seed * 1103515245 + 12345) >>> 0;
    values[i] = seed / 2 ** 32;
  }
  return values;
}

function main({ impl, op, size, n }) {
  const Class = getClass(impl);
  // ArrayHeap gets a comparator; PriorityQueue uses its natural order.
  let options;
  if (impl === 'ArrayHeap') options = compare;
  else if (impl === 'FifoPriorityQueue') options = { ties: 'fifo' };
  const values = randomValues(4096);
  const mask = values.length - 1;
  let sum = 0;
  if (op === 'heapify') {
    const input = Array.from(randomValues(size));
    const rounds = Math.max(1, Math.round(n / size));
    bench.start();
    for (let i = 0; i < rounds; i++) {
      sum += Class.from(input, options).size;
    }
    bench.end(rounds * size);
  } else {
    const queue = Class.from(randomValues(size), options);
    if (op === 'hold') {
      bench.start();
      for (let i = 0; i < n; i++) {
        queue.push(queue.pop() + values[i & mask]);
      }
      bench.end(n);
    } else {
      let last = queue.pop();
      bench.start();
      for (let i = 0; i < n; i++) {
        last = queue.pushPop(last + values[i & mask]);
      }
      bench.end(n);
    }
    sum += queue.pop();
  }
  assert.ok(sum >= 0);
}
