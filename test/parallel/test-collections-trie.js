// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/trie is an experimental feature and might change at ' +
  'any time');

const { Trie, FrozenTrie } = require('node:collections/trie');

assert.throws(() => require('collections/trie'), { code: 'MODULE_NOT_FOUND' });

// Code unit order, as by the default Array.prototype.sort().
function sorted(keys) {
  return [...keys].sort();
}

// A naive model of the prefix operations.
function longestPrefixOf(keys, text) {
  let best;
  for (const key of keys) {
    if (text.startsWith(key) && (best === undefined || key.length > best.length)) {
      best = key;
    }
  }
  return best;
}

function withPrefix(map, prefix) {
  return sorted([...map.keys()].filter((key) => key.startsWith(prefix)));
}

// Checks every read operation of a Trie or FrozenTrie against a Map.
function check(trie, map, probes) {
  assert.strictEqual(trie.size, map.size);
  const keys = sorted(map.keys());
  assert.deepStrictEqual([...trie.keys()], keys);
  assert.deepStrictEqual([...trie.values()], keys.map((key) => map.get(key)));
  assert.deepStrictEqual([...trie], keys.map((key) => [key, map.get(key)]));
  const each = [];
  trie.forEach((value, key) => each.push([key, value]));
  assert.deepStrictEqual(each, [...trie.entries()]);
  for (const probe of probes) {
    assert.strictEqual(trie.has(probe), map.has(probe));
    assert.strictEqual(trie.get(probe), map.get(probe));
    const longest = longestPrefixOf(keys, probe);
    assert.strictEqual(trie.longestPrefixOf(probe), longest);
    assert.deepStrictEqual(trie.longestPrefixEntry(probe),
                           longest === undefined ? undefined :
                             [longest, map.get(longest)]);
    const expected = withPrefix(map, probe);
    assert.deepStrictEqual([...trie.keysWithPrefix(probe)], expected);
    assert.deepStrictEqual([...trie.valuesWithPrefix(probe)],
                           expected.map((key) => map.get(key)));
    assert.deepStrictEqual([...trie.entriesWithPrefix(probe)],
                           expected.map((key) => [key, map.get(key)]));
    assert.strictEqual(trie.hasPrefix(probe), expected.length > 0);
  }
}

for (const Class of [Trie, FrozenTrie]) {
  const name = Class.name;

  {
    // Empty trie.
    const trie = Class === Trie ? new Trie() : FrozenTrie.from([]);
    assert.strictEqual(trie.size, 0);
    assert.strictEqual(trie.get(''), undefined);
    assert.strictEqual(trie.has(''), false);
    assert.strictEqual(trie.longestPrefixOf('abc'), undefined);
    assert.strictEqual(trie.longestPrefixEntry('abc'), undefined);
    assert.strictEqual(trie.hasPrefix(''), false);
    assert.deepStrictEqual([...trie], []);
    assert.deepStrictEqual([...trie.keysWithPrefix('')], []);
    assert.strictEqual(Object.prototype.toString.call(trie),
                       `[object ${name}]`);
    assert.strictEqual(inspect(trie), `${name}(0) {}`);
  }

  {
    // The constructor takes entries, like Map.
    const trie = new Class([['b', 1], ['a', 2], ['b', 3]]);
    assert.deepStrictEqual([...trie], [['a', 2], ['b', 3]]);
    assert.strictEqual(new Class(null).size, 0);
    assert.throws(() => new Class([1]), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Class([[1, 1]]), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Class(1), TypeError);
  }

  {
    // Prefix operations, including the empty key, keys that are prefixes of
    // other keys, and keys that end inside an edge.
    const entries = [
      ['', 'root'], ['/', 'slash'], ['/api', 'api'], ['/api/users', 'users'],
      ['/api/users/me', 'me'], ['/apix', 'apix'], ['/b', 'b'],
    ];
    const trie = Class.from ? Class.from(entries) : new Class(entries);
    assert.strictEqual(trie.longestPrefixOf('/api/users/42'), '/api/users');
    assert.deepStrictEqual(trie.longestPrefixEntry('/api/use'),
                           ['/api', 'api']);
    assert.strictEqual(trie.longestPrefixOf('x'), '');
    assert.strictEqual(trie.longestPrefixOf('/ap'), '/');
    // The longest key that matches the first code unit of each edge is not
    // always a prefix.
    assert.strictEqual(trie.longestPrefixOf('/api/usXrs/me'), '/api');
    assert.strictEqual(trie.longestPrefixOf('/aXi'), '/');
    assert.strictEqual(trie.get('/aXi'), undefined);
    assert.strictEqual(trie.has('/api/usXrs'), false);
    assert.deepStrictEqual([...trie.keysWithPrefix('/ap')],
                           ['/api', '/api/users', '/api/users/me', '/apix']);
    assert.deepStrictEqual([...trie.keysWithPrefix('/api/')],
                           ['/api/users', '/api/users/me']);
    assert.deepStrictEqual([...trie.keysWithPrefix('/api/users/me/')], []);
    assert.deepStrictEqual([...trie.keysWithPrefix('/c')], []);
    assert.strictEqual(trie.hasPrefix('/api/u'), true);
    assert.strictEqual(trie.hasPrefix('/api/x'), false);
    assert.strictEqual(trie.hasPrefix('/api/users/me!'), false);
  }

  {
    // Keys are ordered by UTF-16 code units, as by Array.prototype.sort(),
    // and code units are matched one at a time, so surrogate pairs work.
    const keys = ['b', 'B', 'a', '\u00e9', '\ud83d\ude00', '\ud83d\ude01',
                  '\uffff', 'aa', 'a\u0000', '\u0000'];
    const trie = Class.from ? Class.from(keys.map((k) => [k, k])) :
      new Class(keys.map((k) => [k, k]));
    assert.deepStrictEqual([...trie.keys()], sorted(keys));
    assert.deepStrictEqual([...trie.keysWithPrefix('\ud83d')],
                           ['\ud83d\ude00', '\ud83d\ude01']);
    assert.strictEqual(trie.longestPrefixOf('\ud83d\ude01!'), '\ud83d\ude01');
  }

  {
    // Values can be anything, including undefined.
    const object = {};
    const trie = new Class([['u', undefined], ['o', object]]);
    assert.strictEqual(trie.has('u'), true);
    assert.strictEqual(trie.get('u'), undefined);
    assert.strictEqual(trie.get('o'), object);
    assert.deepStrictEqual(trie.longestPrefixEntry('uu'), ['u', undefined]);
  }

  {
    // Iterators and forEach().
    const trie = new Class([['b', 2], ['a', 1], ['c', 3]]);
    assert.strictEqual(trie[Symbol.iterator], trie.entries);
    for (const key of Reflect.ownKeys(Class.prototype)) {
      assert.strictEqual(
        Object.getOwnPropertyDescriptor(Class.prototype, key).enumerable,
        false);
    }
    const iterator = trie.keys();
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       `[object ${name} Iterator]`);
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
    assert.deepStrictEqual(trie.values().map((x) => x * 10).toArray(),
                           [10, 20, 30]);
    assert.deepStrictEqual([...iterator], ['a', 'b', 'c']);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
    const thisArg = {};
    const calls = [];
    trie.forEach(function(value, key, target) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(target, trie);
      calls.push([key, value]);
    }, thisArg);
    assert.deepStrictEqual(calls, [['a', 1], ['b', 2], ['c', 3]]);
    assert.throws(() => trie.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // Validation.
    const trie = new Class([['a', 1]]);
    for (const bad of [1, undefined, null, {}, Symbol('a'), ['a']]) {
      assert.throws(() => trie.get(bad), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.has(bad), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.longestPrefixOf(bad),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.longestPrefixEntry(bad),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.hasPrefix(bad), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.keysWithPrefix(bad),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.valuesWithPrefix(bad),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => trie.entriesWithPrefix(bad),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      if (Class === Trie) {
        assert.throws(() => trie.set(bad, 1), { code: 'ERR_INVALID_ARG_TYPE' });
        assert.throws(() => trie.delete(bad), { code: 'ERR_INVALID_ARG_TYPE' });
      }
    }
  }

  {
    // inspect()
    const trie = new Class([['b', { x: 1 }], ['a', 1]]);
    assert.strictEqual(inspect(trie), `${name}(2) { 'a' => 1, 'b' => { x: 1 } }`);
    assert.strictEqual(inspect(trie, { depth: 0 }),
                       `${name}(2) { 'a' => 1, 'b' => [Object] }`);
    assert.strictEqual(inspect({ a: { b: trie } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
    assert.strictEqual(inspect(trie, { maxArrayLength: 1 }),
                       `${name}(2) { 'a' => 1, ... 1 more item }`);
  }
}

{
  // Trie: set() returns the trie, delete() returns whether there was a key,
  // and clear() empties it.
  const trie = new Trie();
  assert.strictEqual(trie.set('ab', 1), trie);
  trie.set('abc', 2).set('', 0).set('ab', 3);
  assert.strictEqual(trie.size, 3);
  assert.strictEqual(trie.get('ab'), 3);
  assert.strictEqual(trie.delete('a'), false);
  assert.strictEqual(trie.delete('abcd'), false);
  assert.strictEqual(trie.delete('ab'), true);
  assert.strictEqual(trie.delete('ab'), false);
  assert.strictEqual(trie.delete(''), true);
  assert.deepStrictEqual([...trie], [['abc', 2]]);
  trie.clear();
  assert.strictEqual(trie.size, 0);
  assert.deepStrictEqual([...trie], []);
  trie.set('x', 1);
  assert.deepStrictEqual([...trie], [['x', 1]]);
}

{
  // A FrozenTrie is a snapshot: later changes to the Trie don't affect it.
  const trie = new Trie([['a', 1], ['ab', 2]]);
  const frozen = trie.freeze();
  assert.ok(frozen instanceof FrozenTrie);
  trie.set('a', 10);
  trie.delete('ab');
  trie.set('b', 3);
  assert.deepStrictEqual([...frozen], [['a', 1], ['ab', 2]]);
  assert.strictEqual(typeof frozen.set, 'undefined');
  assert.strictEqual(typeof frozen.delete, 'undefined');
  assert.strictEqual(typeof frozen.clear, 'undefined');
}

{
  // Trie iterators are live, like Map iterators but in key order: keys added
  // after the last key visited are visited, keys deleted before they are
  // reached are not, and an iterator that is done stays done.
  const trie = new Trie([['b', 1], ['d', 2], ['f', 3]]);
  const iterator = trie.keys();
  assert.strictEqual(iterator.next().value, 'b');
  trie.set('a', 0); // Before the position: not visited.
  trie.set('c', 0); // After the position: visited.
  assert.strictEqual(iterator.next().value, 'c');
  trie.delete('d');
  assert.strictEqual(iterator.next().value, 'f');
  trie.set('g', 0);
  assert.strictEqual(iterator.next().value, 'g');
  assert.strictEqual(iterator.next().done, true);
  trie.set('h', 0);
  assert.strictEqual(iterator.next().done, true);

  // Deleting the current key, including when that merges nodes.
  const merged = new Trie([['ab', 1], ['abc', 2], ['abd', 3], ['abe', 4]]);
  const visited = [];
  for (const [key] of merged) {
    visited.push(key);
    merged.delete(key);
    if (key === 'abc') merged.delete('abd');
  }
  assert.deepStrictEqual(visited, ['ab', 'abc', 'abe']);
  assert.strictEqual(merged.size, 0);

  // After the current key is deleted, the iterator continues after it even
  // where the remaining edges diverge from it partway through a label.
  const diverged = new Trie([['aac', 1], ['aad', 2], ['b', 3], ['aae', 4]]);
  const divergedIterator = diverged.keys();
  assert.strictEqual(divergedIterator.next().value, 'aac');
  assert.strictEqual(divergedIterator.next().value, 'aad');
  diverged.delete('aad');
  diverged.delete('aae');
  assert.deepStrictEqual([...divergedIterator], ['b']);

  // Adding keys that split the edges above the iterator's position and
  // inside its prefix.
  const split = new Trie([['abcx', 1], ['abcy', 2]]);
  const prefixed = split.keysWithPrefix('ab');
  assert.strictEqual(prefixed.next().value, 'abcx');
  split.set('a', 0);
  split.set('abd', 0);
  split.set('abcxx', 0);
  split.set('ac', 0);
  assert.deepStrictEqual([...prefixed], ['abcxx', 'abcy', 'abd']);

  // forEach() follows the same rules.
  const each = new Trie([['a', 1], ['b', 2], ['c', 3]]);
  const calls = [];
  each.forEach((value, key) => {
    calls.push(key);
    if (key === 'a') {
      each.delete('b');
      each.set('bb', 0);
    }
    if (key === 'c') each.set('d', 0);
  });
  assert.deepStrictEqual(calls, ['a', 'bb', 'c', 'd']);

  // clear() ends live iterators, but keys added after it are visited when
  // they come after the last key visited.
  const cleared = new Trie([['a', 1], ['b', 2]]);
  const clearedIterator = cleared.keys();
  clearedIterator.next();
  cleared.clear();
  cleared.set('0', 0);
  cleared.set('c', 0);
  assert.deepStrictEqual([...clearedIterator], ['c']);
}

{
  // Randomized model test against a Map, with keys over a small alphabet so
  // that there are many shared prefixes, splits and merges. FrozenTries are
  // taken along the way.
  let seed = 1;
  function random(n) {
    seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff;
    return (seed >>> 8) % n;
  }
  const alphabet = ['a', 'b', 'c', '/', '\u00ff', '\ud800', '\udc00'];
  function randomKey() {
    let key = '';
    const length = random(7);
    for (let i = 0; i < length; i++) key += alphabet[random(alphabet.length)];
    return key;
  }

  const trie = new Trie();
  const map = new Map();
  for (let round = 0; round < 40; round++) {
    const ops = 50 + random(200);
    const deleting = round % 3 === 2;
    for (let i = 0; i < ops; i++) {
      const key = randomKey();
      if (deleting ? random(4) !== 0 : random(4) === 0) {
        assert.strictEqual(trie.delete(key), map.delete(key));
      } else {
        trie.set(key, i);
        map.set(key, i);
      }
    }
    const probes = [];
    for (let i = 0; i < 20; i++) probes.push(randomKey());
    probes.push(...[...map.keys()].slice(0, 10));
    check(trie, map, probes);
    check(trie.freeze(), map, probes);
    if (round === 20) {
      trie.clear();
      map.clear();
    }
  }

  // Iteration while mutating, against a model that follows the same rules:
  // the next key is the smallest key greater than the last one returned.
  for (let round = 0; round < 20; round++) {
    const prefix = round % 2 === 0 ? '' : alphabet[random(3)];
    const iterator = trie.keysWithPrefix(prefix);
    let last;
    for (let step = 0; ; step++) {
      for (let i = step < 100 ? random(4) : 0; i > 0; i--) {
        if (random(2) === 0) {
          const existing = [...map.keys()];
          const key = random(2) === 0 && existing.length > 0 ?
            existing[random(existing.length)] : randomKey();
          assert.strictEqual(trie.delete(key), map.delete(key));
        } else {
          const key = randomKey();
          trie.set(key, i);
          map.set(key, i);
        }
      }
      let expected;
      for (const key of map.keys()) {
        if (key.startsWith(prefix) && (last === undefined || key > last) &&
            (expected === undefined || key < expected)) {
          expected = key;
        }
      }
      const { value, done } = iterator.next();
      if (expected === undefined) {
        assert.strictEqual(done, true);
        assert.strictEqual(iterator.next().done, true);
        break;
      }
      assert.strictEqual(value, expected);
      last = value;
    }
  }
  check(trie, map, ['', 'a', 'ab', '/']);
}

{
  // Many keys, to exercise large fanout (binary search), growth of the node
  // arrays and compaction of the child slots after deletes.
  const trie = new Trie();
  const map = new Map();
  for (let i = 0; i < 3000; i++) {
    const key = String.fromCharCode(32 + (i % 300)) + (i * 7919).toString(36);
    trie.set(key, i);
    map.set(key, i);
  }
  for (let i = 0; i < 3000; i += 2) {
    const key = String.fromCharCode(32 + (i % 300)) + (i * 7919).toString(36);
    assert.strictEqual(trie.delete(key), true);
    map.delete(key);
  }
  for (let i = 0; i < 1000; i++) {
    trie.set(`/x/${i}`, i);
    map.set(`/x/${i}`, i);
  }
  const probes = [' ', '/', '/x/1', '/x/99', '/x/999!', 'zz', '\u0100'];
  check(trie, map, probes);
  check(trie.freeze(), map, probes);
  check(FrozenTrie.from(map), map, probes);
}

{
  // Nodes that are split and merged stay in order, while the trie grows, is
  // emptied and is filled again.
  const trie = new Trie();
  const map = new Map();
  let seed = 3;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  const probes = ['', 'a', 'ab', 'abc', 'ca', '\uffffa'];
  for (let round = 0; round < 3; round++) {
    for (let i = 0; i < 1500; i++) {
      let key = '';
      for (let length = random(7); length > 0; length--) {
        key += 'abc\uffff'[random(4)];
      }
      if (random(3) === 0) {
        assert.strictEqual(trie.delete(key), map.delete(key));
      } else {
        trie.set(key, i);
        map.set(key, i);
      }
      if (i % 100 === 0) {
        assert.deepStrictEqual([...trie.keys()], sorted(map.keys()));
      }
    }
    check(trie, map, probes);
    trie.clear();
    map.clear();
    assert.deepStrictEqual([...trie], []);
  }
}

{
  // A node with many children, which are added and removed in any order.
  const trie = new Trie();
  const map = new Map();
  let seed = 5;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  for (let i = 0; i < 4000; i++) {
    const key = String.fromCharCode(0x100 + random(600)) +
      (random(2) === 0 ? 'x' : '');
    if (random(3) === 0) {
      assert.strictEqual(trie.delete(key), map.delete(key));
    } else {
      trie.set(key, i);
      map.set(key, i);
    }
  }
  check(trie, map, ['', '\u0100', '\u0101x', '\u0400', '\u0400x']);
  for (const key of [...map.keys()]) {
    assert.strictEqual(trie.delete(key), true);
    map.delete(key);
    if (map.size % 50 === 0) {
      assert.deepStrictEqual([...trie.keys()], sorted(map.keys()));
    }
  }
  assert.strictEqual(trie.size, 0);
}
