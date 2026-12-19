'use strict';

// Compares PatternTrie with a list of regular expressions tested in turn, as
// simple routers and topic matchers do. In 'path' syntax, match and lookup
// find the route of URL-like paths, a mix of static routes, routes with
// parameters, tail wildcards and misses. In 'mqtt' syntax, matchAll finds all
// the topic filters that match a topic. 'regexp' is match with a syntax
// function in which each parameter must match /^\d+$/, and 'select' is match
// with a select callback that accepts every route. The regular expressions
// are tried from the most specific pattern down, so both find the same route.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['RegExpList', 'PatternTrie'],
  op: ['match', 'lookup', 'matchAll', 'regexp', 'select'],
  patterns: [100, 1000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

// What the params of lookup() inherit from, as in PatternTrie.
const kNoProperties = Object.freeze({ __proto__: null });

function makeRandom() {
  let seed = 42;
  return (n) => {
    seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff;
    return (seed >>> 8) % n;
  };
}

const resources = ['users', 'orders', 'items', 'products', 'posts',
                   'comments', 'carts', 'invoices', 'teams', 'projects'];
const actions = ['', '/edit', '/history', '/settings', '/members'];

function makeRoutes(count) {
  const routes = [];
  for (let v = 0; routes.length < count; v++) {
    for (const resource of resources) {
      const base = `/api/v${v}/${resource}`;
      routes.push(base, `${base}/new`, `${base}/search`);
      for (const action of actions) routes.push(`${base}/:id${action}`);
      routes.push(`${base}/:id/notes/:note`, `/static/v${v}/${resource}/*`);
    }
  }
  return routes.slice(0, count);
}

function makePaths(routes, random) {
  const paths = [];
  for (let i = 0; i < 1024; i++) {
    const route = routes[random(routes.length)];
    let path = route.replace(/:\w+/g, () => String(random(100000)))
                    .replace('*', 'css/site.css');
    if (random(8) === 0) path += '/missing';
    paths.push(path);
  }
  return paths;
}

function makeTopics(count, random) {
  const words = ['home', 'office', 'kitchen', 'temp', 'humidity', 'sensor1',
                 'sensor2', 'status', 'lights', 'door', 'garage', 'yard'];
  const levels = () => {
    const out = [];
    for (let i = 2 + random(4); i > 0; i--) out.push(words[random(words.length)]);
    return out;
  };
  const filters = new Set();
  while (filters.size < count) {
    const filter = levels().map((word) => (random(5) === 0 ? '+' : word));
    if (random(5) === 0) filter.push('#');
    filters.add(filter.join('/'));
  }
  const topics = [];
  for (let i = 0; i < 1024; i++) topics.push(levels().join('/'));
  return { filters: [...filters], topics };
}

function escape(text) {
  return text.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}

// The specificity of a pattern, as PatternTrie defines it: literal segments
// before single wildcards before tails.
// ':name' is a parameter of digits, and '*' a tail.
function digitsSyntax(pattern) {
  return pattern.split(/(:\w+|\*)/).filter(Boolean).map((part) => {
    if (part === '*') return { type: 'tail', name: '*' };
    if (part[0] !== ':') return part;
    return { type: 'param', name: part.slice(1), pattern: /^\d+$/ };
  });
}

function rank(segments, single, tail) {
  return segments.map((s) => (s === tail ? 2 : single(s) ? 1 : 0));
}

function compareRanks(a, b) {
  for (let i = 0; i < Math.min(a.length, b.length); i++) {
    if (a[i] !== b[i]) return a[i] - b[i];
  }
  return a.length - b.length;
}

class RegExpList {
  constructor(entries, syntax) {
    const mqtt = syntax === 'mqtt';
    const param = syntax === digitsSyntax ? '(\\d+)' : mqtt ? '([^/]*)' : '([^/]+)';
    const single = mqtt ? (s) => s === '+' : (s) => s[0] === ':';
    const tail = mqtt ? '#' : '*';
    this.routes = entries.map(([pattern, value]) => {
      const segments = pattern.split('/');
      const keys = [];
      let source = '';
      for (let i = 0; i < segments.length; i++) {
        const s = segments[i];
        if (s === tail) {
          keys.push(tail);
          source += mqtt ? (i === 0 ? '(.*)' : '(?:/(.*))?') : '/(.*)';
          continue;
        }
        if (i > 0) source += '/';
        if (single(s)) {
          keys.push(mqtt ? `${keys.length}` : s.slice(1));
          source += param;
        } else {
          source += escape(s);
        }
      }
      return { pattern, value, keys, regexp: new RegExp(`^${source}$`),
               rank: rank(segments, single, tail) };
    });
    this.routes.sort((a, b) => compareRanks(a.rank, b.rank));
  }

  match(path, captures, select) {
    for (const route of this.routes) {
      const m = route.regexp.exec(path);
      if (m !== null) {
        let result = route.value;
        if (select !== undefined) {
          result = select(route.value, route.pattern);
          if (result === undefined) continue;
        }
        captures.length = m.length - 1;
        for (let i = 1; i < m.length; i++) captures[i - 1] = m[i];
        return result;
      }
    }
    return undefined;
  }

  lookup(path) {
    for (const route of this.routes) {
      const m = route.regexp.exec(path);
      if (m !== null) {
        // The fastest way to create it, which is what PatternTrie does.
        // eslint-disable-next-line node-core/prefer-proto
        const params = Object.create(kNoProperties);
        for (let i = 0; i < route.keys.length; i++) params[route.keys[i]] = m[i + 1];
        return { pattern: route.pattern, value: route.value, params };
      }
    }
    return undefined;
  }

  matchAll(path) {
    const out = [];
    for (const route of this.routes) {
      if (route.regexp.test(path)) out.push([route.pattern, route.value]);
    }
    return out;
  }
}

function main({ impl, op, patterns, n }) {
  const { PatternTrie } = require('node:collections/trie');
  const random = makeRandom();
  const syntax = op === 'matchAll' ? 'mqtt' :
    op === 'regexp' ? digitsSyntax : 'path';
  let entries;
  let inputs;
  if (syntax === 'mqtt') {
    const { filters, topics } = makeTopics(patterns, random);
    entries = filters.map((filter, i) => [filter, i + 1]);
    inputs = topics;
  } else {
    const routes = makeRoutes(patterns);
    entries = routes.map((route, i) => [route, i + 1]);
    inputs = makePaths(routes, random);
  }
  const structure = impl === 'PatternTrie' ?
    new PatternTrie(entries, { syntax }) : new RegExpList(entries, syntax);

  let sum = 0;
  if (op === 'match' || op === 'regexp') {
    const captures = [];
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += structure.match(inputs[i & 1023], captures) ?? 0;
    }
    bench.end(n);
  } else if (op === 'select') {
    const captures = [];
    const select = (value) => value;
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += structure.match(inputs[i & 1023], captures, select) ?? 0;
    }
    bench.end(n);
  } else if (op === 'lookup') {
    bench.start();
    for (let i = 0; i < n; i++) {
      const result = structure.lookup(inputs[i & 1023]);
      if (result !== undefined) sum += result.value;
    }
    bench.end(n);
  } else {
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += structure.matchAll(inputs[i & 1023]).length;
    }
    bench.end(n);
  }
  // Some of the inputs match, but a short run might only see misses.
  assert.ok(sum > 0 || n < 1024);
}
