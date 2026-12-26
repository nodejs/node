'use strict';

// Compares IndexedPriorityQueue with the ways applications usually get
// decrease-key today, using a workload like Dijkstra's algorithm or a timer
// wheel: `size` keys are queued, and each operation pops the key with the
// smallest priority, queues it again with a larger priority, and decreases
// the priority of two other keys.
// SortedArray keeps { key, priority } objects sorted by priority, and finds a
// key with a linear search to change it. LazyArrayHeap is a binary heap in an
// Array that pushes a new entry for each change and skips stale entries when
// popping, with a Map from key to current priority.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['SortedArray', 'LazyArrayHeap', 'IndexedPriorityQueue'],
  size: [64, 8192],
  n: [2e4],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class SortedArray {
  // Sorted in descending order, so that pop() takes the end.
  entries = [];
  set(key, priority) {
    const entries = this.entries;
    const index = entries.findIndex((entry) => entry.key === key);
    if (index !== -1) entries.splice(index, 1);
    let low = 0;
    let high = entries.length;
    while (low < high) {
      const mid = (low + high) >>> 1;
      if (entries[mid].priority > priority) low = mid + 1;
      else high = mid;
    }
    entries.splice(low, 0, { key, priority });
  }
  get(key) {
    return this.entries.find((entry) => entry.key === key)?.priority;
  }
  peekPriority() { return this.entries.at(-1).priority; }
  pop() { return this.entries.pop().key; }
}

class LazyArrayHeap {
  heap = [];
  current = new Map();
  set(key, priority) {
    this.current.set(key, priority);
    const heap = this.heap;
    heap.push({ key, priority });
    let i = heap.length - 1;
    while (i > 0) {
      const parent = (i - 1) >> 1;
      if (heap[i].priority >= heap[parent].priority) break;
      [heap[i], heap[parent]] = [heap[parent], heap[i]];
      i = parent;
    }
  }
  get(key) { return this.current.get(key); }
  #clean() {
    for (;;) {
      const top = this.heap[0];
      if (this.current.get(top.key) === top.priority) return;
      this.#removeTop();
    }
  }
  #removeTop() {
    const heap = this.heap;
    const top = heap[0];
    const last = heap.pop();
    if (heap.length > 0) {
      heap[0] = last;
      let i = 0;
      const length = heap.length;
      for (;;) {
        const left = 2 * i + 1;
        const right = left + 1;
        let smallest = i;
        if (left < length && heap[left].priority < heap[smallest].priority) {
          smallest = left;
        }
        if (right < length && heap[right].priority < heap[smallest].priority) {
          smallest = right;
        }
        if (smallest === i) break;
        [heap[i], heap[smallest]] = [heap[smallest], heap[i]];
        i = smallest;
      }
    }
    return top;
  }
  peekPriority() {
    this.#clean();
    return this.heap[0].priority;
  }
  pop() {
    this.#clean();
    const { key } = this.#removeTop();
    this.current.delete(key);
    return key;
  }
}

function create(impl) {
  if (impl === 'SortedArray') return new SortedArray();
  if (impl === 'LazyArrayHeap') return new LazyArrayHeap();
  const { IndexedPriorityQueue } = require('node:collections/heap');
  return new IndexedPriorityQueue();
}

function main({ impl, size, n }) {
  const queue = create(impl);
  for (let i = 0; i < size; i++) queue.set(i, i);
  let seed = 42;
  const random = () => {
    seed = (seed * 1103515245 + 12345) >>> 0;
    return seed;
  };
  bench.start();
  for (let i = 0; i < n; i++) {
    const priority = queue.peekPriority();
    const key = queue.pop();
    queue.set(key, priority + size + (random() & 63));
    for (let j = 0; j < 2; j++) {
      const other = random() % size;
      const current = queue.get(other);
      if (current !== undefined && current > priority + 1) {
        queue.set(other, current - 1);
      }
    }
  }
  bench.end(n);
  assert.ok(queue.peekPriority() >= 0);
}
