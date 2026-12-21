'use strict';

// This file is a port of the range-tree merge from v8-coverage.
// MIT License
// Copyright (c) 2015-2017 Charles Samborski
// https://github.com/demurgos/v8-coverage
//
// V8 omits a nested block when its count equals its parent's. Merging two
// process coverages must recover those omitted uncovered blocks by summing,
// for each source position, the count of the innermost range that contains it
// in each process. See https://github.com/nodejs/node/issues/66860.
//
// Source-mapped ranges are not always nested or pre-order sorted. The merge
// sorts and validates its input and falls back to the previous set-based
// merge when ranges do not nest.

const {
  ArrayFrom,
  ArrayPrototypePush,
  ArrayPrototypeSort,
  ArrayPrototypeSplice,
  ArrayPrototypeUnshift,
  MathMax,
  SafeMap,
  SafeSet,
} = primordials;

class RangeTree {
  constructor(start, end, delta, children) {
    this.start = start;
    this.end = end;
    this.delta = delta;
    this.children = children;
  }

  /**
   * Builds a range tree from coverage ranges.
   * Ranges must be well-formed and pre-order sorted.
   * @param {{ startOffset: number, endOffset: number, count: number }[]} ranges
   * @returns {RangeTree}
   */
  static fromSortedRanges(ranges) {
    let root;
    // Stack of parent trees and parent counts.
    const stack = [];
    for (let i = 0; i < ranges.length; ++i) {
      const range = ranges[i];
      const node = new RangeTree(
        range.startOffset, range.endOffset, range.count, [],
      );
      if (root === undefined) {
        root = node;
        ArrayPrototypePush(stack, [node, range.count]);
        continue;
      }
      let parent;
      let parentCount;
      while (true) {
        const parentEntry = stack[stack.length - 1];
        parent = parentEntry[0];
        parentCount = parentEntry[1];
        if (range.startOffset < parent.end) {
          break;
        }
        stack.pop();
      }
      node.delta -= parentCount;
      ArrayPrototypePush(parent.children, node);
      ArrayPrototypePush(stack, [node, range.count]);
    }
    return root;
  }

  /**
   * Collapses redundant children in place.
   * @returns {void}
   */
  normalize() {
    const children = [];
    let curEnd;
    let head;
    const tail = [];
    for (let i = 0; i < this.children.length; ++i) {
      const child = this.children[i];
      if (head === undefined) {
        head = child;
      } else if (child.delta === head.delta && child.start === curEnd) {
        ArrayPrototypePush(tail, child);
      } else {
        endChain();
        head = child;
      }
      curEnd = child.end;
    }
    if (head !== undefined) {
      endChain();
    }

    if (children.length === 1) {
      const child = children[0];
      if (child.start === this.start && child.end === this.end) {
        this.delta += child.delta;
        this.children = child.children;
        return;
      }
    }
    this.children = children;

    function endChain() {
      if (tail.length !== 0) {
        head.end = tail[tail.length - 1].end;
        for (let i = 0; i < tail.length; ++i) {
          const tailTree = tail[i];
          for (let j = 0; j < tailTree.children.length; ++j) {
            const subChild = tailTree.children[j];
            subChild.delta += tailTree.delta - head.delta;
            ArrayPrototypePush(head.children, subChild);
          }
        }
        tail.length = 0;
      }
      head.normalize();
      ArrayPrototypePush(children, head);
    }
  }

  /**
   * Splits this tree at `value`.
   * Requires `this.start < value && value < this.end`.
   * @param {number} value
   * @returns {RangeTree} Right part
   */
  split(value) {
    let leftChildLen = this.children.length;
    let mid;
    for (let i = 0; i < this.children.length; ++i) {
      const child = this.children[i];
      if (child.start < value && value < child.end) {
        mid = child.split(value);
        leftChildLen = i + 1;
        break;
      } else if (child.start >= value) {
        leftChildLen = i;
        break;
      }
    }
    const rightLen = this.children.length - leftChildLen;
    const rightChildren =
      ArrayPrototypeSplice(this.children, leftChildLen, rightLen);
    if (mid !== undefined) {
      ArrayPrototypeUnshift(rightChildren, mid);
    }
    const result = new RangeTree(value, this.end, this.delta, rightChildren);
    this.end = value;
    return result;
  }

  /**
   * Get the range coverages corresponding to the tree.
   * The ranges are pre-order sorted.
   * @returns {{ startOffset: number, endOffset: number, count: number }[]}
   */
  toRanges() {
    const ranges = [];
    const stack = [[this, 0]];
    while (stack.length > 0) {
      const curEntry = stack.pop();
      const cur = curEntry[0];
      const parentCount = curEntry[1];
      const count = parentCount + cur.delta;
      ArrayPrototypePush(ranges, {
        __proto__: null,
        startOffset: cur.start,
        endOffset: cur.end,
        count,
      });
      for (let i = cur.children.length - 1; i >= 0; --i) {
        ArrayPrototypePush(stack, [cur.children[i], count]);
      }
    }
    return ranges;
  }
}

class RangeTreeWithParent {
  constructor(parentIndex, tree) {
    this.parentIndex = parentIndex;
    this.tree = tree;
  }
}

class StartEvent {
  constructor(offset, trees) {
    this.offset = offset;
    this.trees = trees;
  }

  /**
   * @param {StartEvent} a
   * @param {StartEvent} b
   * @returns {number}
   */
  static compare(a, b) {
    return a.offset - b.offset;
  }
}

class StartEventQueue {
  constructor(queue) {
    this.queue = queue;
    this.nextIndex = 0;
    this.pendingOffset = 0;
    this.pendingTrees = undefined;
  }

  /**
   * @param {RangeTree[]} parentTrees
   * @returns {StartEventQueue}
   */
  static fromParentTrees(parentTrees) {
    const startToTrees = new SafeMap();
    for (let parentIndex = 0; parentIndex < parentTrees.length; ++parentIndex) {
      const parentTree = parentTrees[parentIndex];
      for (let i = 0; i < parentTree.children.length; ++i) {
        const child = parentTree.children[i];
        let trees = startToTrees.get(child.start);
        if (trees === undefined) {
          trees = [];
          startToTrees.set(child.start, trees);
        }
        ArrayPrototypePush(
          trees, new RangeTreeWithParent(parentIndex, child),
        );
      }
    }
    const queue = [];
    for (const entry of startToTrees) {
      ArrayPrototypePush(queue, new StartEvent(entry[0], entry[1]));
    }
    ArrayPrototypeSort(queue, StartEvent.compare);
    return new StartEventQueue(queue);
  }

  /**
   * @param {number} offset
   * @returns {void}
   */
  setPendingOffset(offset) {
    this.pendingOffset = offset;
  }

  /**
   * @param {RangeTreeWithParent} tree
   * @returns {void}
   */
  pushPendingTree(tree) {
    if (this.pendingTrees === undefined) {
      this.pendingTrees = [];
    }
    ArrayPrototypePush(this.pendingTrees, tree);
  }

  /**
   * @returns {StartEvent|undefined}
   */
  next() {
    const pendingTrees = this.pendingTrees;
    const nextEvent = this.queue[this.nextIndex];
    if (pendingTrees === undefined) {
      this.nextIndex++;
      return nextEvent;
    } else if (nextEvent === undefined) {
      this.pendingTrees = undefined;
      return new StartEvent(this.pendingOffset, pendingTrees);
    } else if (this.pendingOffset < nextEvent.offset) {
      this.pendingTrees = undefined;
      return new StartEvent(this.pendingOffset, pendingTrees);
    }
    if (this.pendingOffset === nextEvent.offset) {
      this.pendingTrees = undefined;
      for (let i = 0; i < pendingTrees.length; ++i) {
        ArrayPrototypePush(nextEvent.trees, pendingTrees[i]);
      }
    }
    this.nextIndex++;
    return nextEvent;
  }
}

/**
 * Merges range trees that share the same start and end.
 * @param {RangeTree[]} trees
 * @returns {RangeTree}
 */
function mergeRangeTrees(trees) {
  if (trees.length <= 1) {
    return trees[0];
  }
  const first = trees[0];
  let delta = 0;
  for (let i = 0; i < trees.length; ++i) {
    delta += trees[i].delta;
  }
  const children = mergeRangeTreeChildren(trees);
  return new RangeTree(first.start, first.end, delta, children);
}

/**
 * @param {RangeTree[]} parentTrees
 * @returns {RangeTree[]}
 */
function mergeRangeTreeChildren(parentTrees) {
  const result = [];
  const startEventQueue = StartEventQueue.fromParentTrees(parentTrees);
  const parentToNested = new SafeMap();
  let openRange;
  while (true) {
    const event = startEventQueue.next();
    if (event === undefined) {
      break;
    }

    if (openRange !== undefined && openRange.end <= event.offset) {
      ArrayPrototypePush(result, nextChild(openRange, parentToNested));
      openRange = undefined;
    }

    if (openRange === undefined) {
      let openRangeEnd = event.offset + 1;
      for (let i = 0; i < event.trees.length; ++i) {
        const wrapped = event.trees[i];
        const parentIndex = wrapped.parentIndex;
        const tree = wrapped.tree;
        openRangeEnd = MathMax(openRangeEnd, tree.end);
        insertChild(parentToNested, parentIndex, tree);
      }
      startEventQueue.setPendingOffset(openRangeEnd);
      openRange = { __proto__: null, start: event.offset, end: openRangeEnd };
    } else {
      for (let i = 0; i < event.trees.length; ++i) {
        const wrapped = event.trees[i];
        const parentIndex = wrapped.parentIndex;
        const tree = wrapped.tree;
        if (tree.end > openRange.end) {
          const right = tree.split(openRange.end);
          startEventQueue.pushPendingTree(
            new RangeTreeWithParent(parentIndex, right),
          );
        }
        insertChild(parentToNested, parentIndex, tree);
      }
    }
  }
  if (openRange !== undefined) {
    ArrayPrototypePush(result, nextChild(openRange, parentToNested));
  }
  return result;
}

/**
 * @param {SafeMap} parentToNested
 * @param {number} parentIndex
 * @param {RangeTree} tree
 * @returns {void}
 */
function insertChild(parentToNested, parentIndex, tree) {
  let nested = parentToNested.get(parentIndex);
  if (nested === undefined) {
    nested = [];
    parentToNested.set(parentIndex, nested);
  }
  ArrayPrototypePush(nested, tree);
}

/**
 * @param {{ start: number, end: number }} openRange
 * @param {SafeMap} parentToNested
 * @returns {RangeTree}
 */
function nextChild(openRange, parentToNested) {
  const matchingTrees = [];
  for (const nested of parentToNested.values()) {
    if (nested.length === 1 &&
        nested[0].start === openRange.start &&
        nested[0].end === openRange.end) {
      ArrayPrototypePush(matchingTrees, nested[0]);
    } else {
      ArrayPrototypePush(
        matchingTrees,
        new RangeTree(openRange.start, openRange.end, 0, nested),
      );
    }
  }
  parentToNested.clear();
  return mergeRangeTrees(matchingTrees);
}

/**
 * @param {{ startOffset: number, endOffset: number }} a
 * @param {{ startOffset: number, endOffset: number }} b
 * @returns {number}
 */
function compareRanges(a, b) {
  if (a.startOffset !== b.startOffset) {
    return a.startOffset - b.startOffset;
  }
  return b.endOffset - a.endOffset;
}

/**
 * @param {{ startOffset: number, endOffset: number, count: number }[]} ranges
 * @returns {{ startOffset: number, endOffset: number, count: number }[]}
 */
function copyRanges(ranges) {
  const copy = [];
  for (let i = 0; i < ranges.length; ++i) {
    const range = ranges[i];
    ArrayPrototypePush(copy, {
      __proto__: null,
      startOffset: range.startOffset,
      endOffset: range.endOffset,
      count: range.count,
    });
  }
  return copy;
}

/**
 * Returns true when `ranges` form a single nested pre-order tree.
 * @param {{ startOffset: number, endOffset: number }[]} ranges
 * @returns {boolean}
 */
function rangesAreWellFormed(ranges) {
  if (ranges.length === 0) {
    return true;
  }
  const stack = [];
  for (let i = 0; i < ranges.length; ++i) {
    const range = ranges[i];
    if (range.endOffset <= range.startOffset) {
      return false;
    }
    while (stack.length > 0 &&
           range.startOffset >= stack[stack.length - 1].endOffset) {
      stack.pop();
    }
    if (stack.length === 0) {
      if (i !== 0) {
        return false;
      }
    } else {
      const parent = stack[stack.length - 1];
      if (range.startOffset < parent.startOffset ||
          range.endOffset > parent.endOffset) {
        return false;
      }
    }
    ArrayPrototypePush(stack, range);
  }
  return true;
}

/**
 * @param {{ startOffset: number, endOffset: number, count: number }[]} ranges
 * @returns {{ startOffset: number, endOffset: number, count: number }[]|undefined}
 */
function prepareRanges(ranges) {
  const copy = copyRanges(ranges);
  ArrayPrototypeSort(copy, compareRanges);
  if (!rangesAreWellFormed(copy)) {
    return undefined;
  }
  return copy;
}

/**
 * @param {{ startOffset: number, endOffset: number }} range
 * @param {{ startOffset: number, endOffset: number }} otherRange
 * @returns {boolean}
 */
function doesRangeEqualOtherRange(range, otherRange) {
  return range.startOffset === otherRange.startOffset &&
         range.endOffset === otherRange.endOffset;
}

/**
 * @param {{ startOffset: number, endOffset: number }} range
 * @param {{ startOffset: number, endOffset: number }} otherRange
 * @returns {boolean}
 */
function doesRangeContainOtherRange(range, otherRange) {
  return range.startOffset <= otherRange.startOffset &&
         otherRange.endOffset <= range.endOffset;
}

/**
 * Previous set-based merge. Used when source-mapped ranges do not nest.
 * @param {{ startOffset: number, endOffset: number, count: number }[]} oldRanges
 * @param {{ startOffset: number, endOffset: number, count: number }[]} newRanges
 * @returns {{ startOffset: number, endOffset: number, count: number }[]}
 */
function legacyMergeFunctionRanges(oldRanges, newRanges) {
  const mergedRanges = new SafeSet();
  const oldCopy = copyRanges(oldRanges);

  for (let i = 0; i < oldCopy.length; ++i) {
    const oldRange = oldCopy[i];
    if (oldRange.count > 0) {
      mergedRanges.add(oldRange);
    }
  }

  for (let i = 0; i < newRanges.length; ++i) {
    const newRange = newRanges[i];
    let exactMatch = false;

    for (let j = 0; j < oldCopy.length; ++j) {
      const oldRange = oldCopy[j];

      if (doesRangeEqualOtherRange(newRange, oldRange)) {
        oldRange.count += newRange.count;
        mergedRanges.add(oldRange);
        exactMatch = true;
        break;
      }

      if (oldRange.count === 0 && newRange.count === 0) {
        if (doesRangeContainOtherRange(oldRange, newRange)) {
          mergedRanges.add(newRange);
        } else if (doesRangeContainOtherRange(newRange, oldRange)) {
          mergedRanges.add(oldRange);
        }
      }
    }

    if (newRange.count > 0 && !exactMatch) {
      mergedRanges.add(newRange);
    }
  }

  return ArrayFrom(mergedRanges);
}

/**
 * Merges two function range lists by summing innermost counts.
 * Ill-formed (for example source-mapped) ranges fall back to a set merge.
 * @param {{ startOffset: number, endOffset: number, count: number }[]} oldRanges
 * @param {{ startOffset: number, endOffset: number, count: number }[]} newRanges
 * @returns {{ startOffset: number, endOffset: number, count: number }[]}
 */
function mergeFunctionRanges(oldRanges, newRanges) {
  const oldPrepared = prepareRanges(oldRanges);
  const newPrepared = prepareRanges(newRanges);
  if (oldPrepared === undefined || newPrepared === undefined) {
    return legacyMergeFunctionRanges(oldRanges, newRanges);
  }
  if (oldPrepared.length === 0) {
    return newPrepared;
  }
  if (newPrepared.length === 0) {
    return oldPrepared;
  }
  // mergeRangeTrees requires identical roots. Source maps can remap the
  // function span differently across processes.
  if (oldPrepared[0].startOffset !== newPrepared[0].startOffset ||
      oldPrepared[0].endOffset !== newPrepared[0].endOffset) {
    return legacyMergeFunctionRanges(oldRanges, newRanges);
  }
  const mergedTree = mergeRangeTrees([
    RangeTree.fromSortedRanges(oldPrepared),
    RangeTree.fromSortedRanges(newPrepared),
  ]);
  mergedTree.normalize();
  return mergedTree.toRanges();
}

module.exports = { mergeFunctionRanges };
