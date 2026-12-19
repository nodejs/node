'use strict';

// Compares exact-key operations of Trie and FrozenTrie with a Map and with
// the naive character trie made of nested Maps that applications often
// write. get looks up keys that are present, set inserts `size` keys into
// an empty structure, again and again, and delete deletes a key and sets it
// again.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'MapOfMaps', 'Trie', 'FrozenTrie'],
  op: ['get', 'set', 'delete'],
  keys: ['paths', 'words'],
  size: [1000, 100000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
  combinationFilter: ({ impl, op }) => impl !== 'FrozenTrie' || op === 'get',
});

// Deterministic key sets. 'paths' are URL-path-like strings such as
// '/api/v2/users/1234/orders', and 'words' are English-like words built
// from syllables. Both have many shared prefixes, as real keys do.
function makeKeys(kind, size) {
  let seed = 42;
  const random = (n) => {
    seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff;
    return (seed >>> 8) % n;
  };
  const segments = ['api', 'v1', 'v2', 'users', 'orders', 'items', 'static',
                    'assets', 'images', 'admin', 'settings', 'search',
                    'products', 'cart', 'checkout', 'blog', 'posts',
                    'comments', 'auth', 'login', 'logout', 'profile'];
  const onsets = ['', 'b', 'c', 'd', 'f', 'g', 'h', 'l', 'm', 'n', 'p', 'r',
                  's', 't', 'v', 'w', 'br', 'ch', 'cl', 'pr', 'sh', 'st',
                  'th', 'tr'];
  const vowels = ['a', 'e', 'i', 'o', 'u', 'ea', 'ou', 'ai'];
  const codas = ['', '', 'n', 'r', 's', 't', 'l', 'ng', 'st', 'nd'];
  const suffixes = ['', '', '', 's', 'ed', 'ing', 'er', 'ly', 'tion'];
  const set = new Set();
  while (set.size < size) {
    let key = '';
    if (kind === 'paths') {
      const depth = 2 + random(4);
      for (let i = 0; i < depth; i++) {
        key += '/' + (random(3) === 0 ? String(random(10000)) :
          segments[random(segments.length)]);
      }
    } else {
      const syllables = 1 + random(4);
      for (let i = 0; i < syllables; i++) {
        key += onsets[random(onsets.length)] + vowels[random(vowels.length)] +
               codas[random(codas.length)];
      }
      key += suffixes[random(suffixes.length)];
    }
    set.add(key);
  }
  const keys = [...set];
  // Shuffle, so that the order of operations is not the order of insertion.
  for (let i = keys.length - 1; i > 0; i--) {
    const j = random(i + 1);
    [keys[i], keys[j]] = [keys[j], keys[i]];
  }
  return keys;
}

class MapOfMaps {
  root = { children: new Map(), has: false, value: undefined };

  set(key, value) {
    let node = this.root;
    for (let i = 0; i < key.length; i++) {
      let child = node.children.get(key[i]);
      if (child === undefined) {
        child = { children: new Map(), has: false, value: undefined };
        node.children.set(key[i], child);
      }
      node = child;
    }
    node.has = true;
    node.value = value;
  }

  get(key) {
    let node = this.root;
    for (let i = 0; i < key.length; i++) {
      node = node.children.get(key[i]);
      if (node === undefined) return undefined;
    }
    return node.value;
  }

  delete(key) {
    let node = this.root;
    for (let i = 0; i < key.length; i++) {
      node = node.children.get(key[i]);
      if (node === undefined) return false;
    }
    const had = node.has;
    node.has = false;
    node.value = undefined;
    return had;
  }
}

function create(impl, entries) {
  const { Trie, FrozenTrie } = require('node:collections/trie');
  switch (impl) {
    case 'Map': return new Map(entries);
    case 'Trie': return new Trie(entries);
    case 'FrozenTrie': return FrozenTrie.from(entries);
    default: {
      const trie = new MapOfMaps();
      for (const [key, value] of entries) trie.set(key, value);
      return trie;
    }
  }
}

function main({ impl, op, keys: kind, size, n }) {
  const keys = makeKeys(kind, size);
  const mask = size - 1;
  let sum = 0;
  if (op === 'set') {
    let structure;
    bench.start();
    for (let i = 0; i < n; i++) {
      const index = i % size;
      if (index === 0) structure = create(impl, []);
      structure.set(keys[index], i);
    }
    bench.end(n);
    sum = structure.get(keys[0]);
  } else {
    const structure = create(impl, keys.map((key, i) => [key, i]));
    if (op === 'get') {
      bench.start();
      for (let i = 0; i < n; i++) {
        sum += structure.get(keys[i % size]);
      }
      bench.end(n);
    } else {
      bench.start();
      for (let i = 0; i < n; i++) {
        const key = keys[(i * 7919) % size];
        structure.delete(key);
        structure.set(key, i);
      }
      bench.end(n);
      sum = structure.get(keys[mask & 7]);
    }
  }
  assert.ok(sum >= 0);
}
