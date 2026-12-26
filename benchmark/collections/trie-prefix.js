'use strict';

// Compares the prefix operations of Trie and FrozenTrie with the naive
// character trie made of nested Maps that applications often write, and with
// a linear scan of a sorted array of keys with startsWith().
// longestPrefixOf finds the longest key that is a prefix of a longer string,
// as a router does with a URL. keysWithPrefix collects all keys that start
// with a prefix, as an autocompletion does. The scan does fewer operations at
// large sizes so that it finishes; the rate is per operation either way.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['scan', 'MapOfMaps', 'Trie', 'FrozenTrie'],
  op: ['longestPrefixOf', 'keysWithPrefix'],
  keys: ['paths', 'words'],
  size: [1000, 100000],
  n: [1e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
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

  longestPrefixOf(text) {
    let node = this.root;
    let best = node.has ? '' : undefined;
    for (let i = 0; i < text.length; i++) {
      node = node.children.get(text[i]);
      if (node === undefined) break;
      if (node.has) best = text.slice(0, i + 1);
    }
    return best;
  }

  keysWithPrefix(prefix) {
    let node = this.root;
    for (let i = 0; i < prefix.length; i++) {
      node = node.children.get(prefix[i]);
      if (node === undefined) return [];
    }
    const result = [];
    const collect = (node, key) => {
      if (node.has) result.push(key);
      for (const [ch, child] of node.children) collect(child, key + ch);
    };
    collect(node, prefix);
    return result;
  }
}

class Scan {
  constructor(keys) {
    this.keys = [...keys].sort();
  }

  longestPrefixOf(text) {
    let best;
    for (const key of this.keys) {
      if (text.startsWith(key) && (best === undefined ||
                                   key.length > best.length)) {
        best = key;
      }
    }
    return best;
  }

  keysWithPrefix(prefix) {
    return this.keys.filter((key) => key.startsWith(prefix));
  }
}

function create(impl, keys) {
  const { Trie, FrozenTrie } = require('node:collections/trie');
  const entries = keys.map((key, i) => [key, i]);
  switch (impl) {
    case 'scan': return new Scan(keys);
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
  const structure = create(impl, keys);
  // Texts that a key is a prefix of, and prefixes of keys.
  const queries = [];
  for (let i = 0; i < 1024; i++) {
    const key = keys[(i * 7919) % size];
    queries.push(op === 'longestPrefixOf' ?
      key + (kind === 'paths' ? '/details?x=1' : 'ness') :
      key.slice(0, Math.max(1, key.length >> 1) + (kind === 'paths' ? 3 : 0)));
  }
  if (impl === 'scan') n = Math.max(1, Math.min(n, Math.floor(1e8 / size)) >> 4);
  let count = 0;
  // Warm up, so that the rate does not depend on how quickly the code is
  // optimized.
  for (let i = 0; i < Math.min(n, 1e4); i++) {
    for (const key of op === 'longestPrefixOf' ?
      [structure.longestPrefixOf(queries[i & 1023])] :
      structure.keysWithPrefix(queries[i & 1023])) {
      if (key !== undefined) count++;
    }
  }
  if (op === 'longestPrefixOf') {
    bench.start();
    for (let i = 0; i < n; i++) {
      if (structure.longestPrefixOf(queries[i & 1023]) !== undefined) count++;
    }
    bench.end(n);
  } else {
    bench.start();
    for (let i = 0; i < n; i++) {
      for (const key of structure.keysWithPrefix(queries[i & 1023])) {
        count += key.length > 0 ? 1 : 0;
      }
    }
    bench.end(n);
  }
  assert.ok(count >= 0);
}
