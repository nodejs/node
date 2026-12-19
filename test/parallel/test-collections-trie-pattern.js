// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/trie is an experimental feature and might change at ' +
  'any time');

const { PatternTrie } = require('node:collections/trie');

// The prototype of the params that lookup() returns, which is the same object
// for all of them.
const paramsPrototype = (() => {
  const trie = new PatternTrie();
  trie.set('/a', 1);
  return Object.getPrototypeOf(trie.lookup('/a').params);
})();

function params(object) {
  return Object.assign({ __proto__: paramsPrototype }, object);
}

{
  // The params inherit nothing, and can't be made to.
  assert.strictEqual(Object.getPrototypeOf(paramsPrototype), null);
  assert.deepStrictEqual(Reflect.ownKeys(paramsPrototype), []);
  assert(Object.isFrozen(paramsPrototype));

  const trie = new PatternTrie();
  trie.set('/:__proto__/:toString', 1);
  trie.set('/a/b/:id', 2);
  const { params: actual } = trie.lookup('/x/y');
  assert.deepStrictEqual(Object.entries(actual),
                         [['__proto__', 'x'], ['toString', 'y']]);
  assert.strictEqual(Object.getPrototypeOf(actual), paramsPrototype);
  const other = trie.lookup('/a/b/7').params;
  assert.strictEqual('toString' in other, false);
  assert.strictEqual('__proto__' in other, false);
  assert.strictEqual(other.id, '7');
}

{
  // Options.
  const trie = new PatternTrie();
  assert.strictEqual(trie.separator, '/');
  assert.strictEqual(trie.syntax, 'path');
  assert.strictEqual(trie.size, 0);
  const mqtt = new PatternTrie(undefined, { syntax: 'mqtt', separator: '.' });
  assert.strictEqual(mqtt.separator, '.');
  assert.strictEqual(mqtt.syntax, 'mqtt');

  assert.throws(() => new PatternTrie(undefined, null),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new PatternTrie(undefined, { syntax: 'glob' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => new PatternTrie(undefined, { separator: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  for (const separator of ['', '//', '\u{1F600}']) {
    assert.throws(() => new PatternTrie(undefined, { separator }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }
  for (const separator of [':', '*']) {
    assert.throws(() => new PatternTrie(undefined, { separator }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    new PatternTrie(undefined, { separator, syntax: 'mqtt' });
  }
  for (const separator of ['+', '#']) {
    assert.throws(() => new PatternTrie(undefined, { separator,
                                                     syntax: 'mqtt' }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    new PatternTrie(undefined, { separator });
  }

  // Entries.
  const fromEntries = new PatternTrie([['/a/:id', 1], ['/b/*', 2]]);
  assert.strictEqual(fromEntries.size, 2);
  assert.strictEqual(fromEntries.match('/a/x'), 1);
  assert.throws(() => new PatternTrie([1]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new PatternTrie(1), TypeError);
}

{
  // Invalid patterns and arguments.
  const trie = new PatternTrie();
  assert.throws(() => trie.set(1, 1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.set('/a/:', 1), {
    code: 'ERR_INVALID_ARG_VALUE',
    message: /has a parameter without a name/,
  });
  assert.throws(() => trie.set('/a/:x/:x', 1), {
    code: 'ERR_INVALID_ARG_VALUE',
    message: /has two parameters named 'x'/,
  });
  assert.throws(() => trie.set('/a/*/b', 1), {
    code: 'ERR_INVALID_ARG_VALUE',
    message: /can only have a tail wildcard at the end/,
  });
  assert.throws(() => trie.match(1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.lookup(1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.matchAll(1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.forEach(1), { code: 'ERR_INVALID_ARG_TYPE' });
  trie.set('/a', 1);
  assert.throws(() => trie.match('/a', {}), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.match('/b', {}), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.match('/a', [], 1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => trie.lookup('/a', {}), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(trie.size, 1);

  const mqtt = new PatternTrie(undefined, { syntax: 'mqtt' });
  for (const pattern of ['a/b+', 'a/#b', 'a/#/b', '+a']) {
    assert.throws(() => mqtt.set(pattern, 1), { code: 'ERR_INVALID_ARG_VALUE' });
  }
  // ':' and '*' are literal in MQTT syntax, and '+' and '#' in path syntax.
  mqtt.set('a/:id/*', 1);
  assert.strictEqual(mqtt.match('a/:id/*'), 1);
  assert.strictEqual(mqtt.match('a/x/y'), undefined);
  trie.set('/c/+/#', 2);
  assert.strictEqual(trie.match('/c/+/#'), 2);
  assert.strictEqual(trie.match('/c/x/y'), undefined);
  // So is ':' after the start of a segment.
  trie.set('/d/a:b', 3);
  assert.strictEqual(trie.match('/d/a:b'), 3);
  assert.strictEqual(trie.match('/d/ab'), undefined);
}

{
  // Path syntax.
  const trie = new PatternTrie();
  trie.set('/users', 'list')
    .set('/users/new', 'new')
    .set('/users/:id', 'show')
    .set('/users/:id/edit', 'edit')
    .set('/static/*', 'static')
    .set('/static/robots.txt', 'robots')
    .set('/:a/:b/x', 'ab')
    .set('/v:version', 'not a parameter');
  const captures = [];
  assert.strictEqual(trie.match('/users', captures), 'list');
  assert.deepStrictEqual(captures, []);
  assert.strictEqual(trie.match('/users/new', captures), 'new');
  assert.strictEqual(trie.match('/users/42', captures), 'show');
  assert.deepStrictEqual(captures, ['42']);
  // A literal is preferred, but matching backtracks to the parameter.
  assert.strictEqual(trie.match('/users/new/edit', captures), 'edit');
  assert.deepStrictEqual(captures, ['new']);
  assert.strictEqual(trie.match('/users/42/x', captures), 'ab');
  assert.deepStrictEqual(captures, ['users', '42']);
  // A parameter matches one non-empty segment.
  assert.strictEqual(trie.match('/users/', captures), undefined);
  assert.strictEqual(trie.match('/users//edit', captures), undefined);
  // A tail matches the rest of the path, which can be empty, but not the
  // separator before it.
  assert.strictEqual(trie.match('/static/a/b.css', captures), 'static');
  assert.deepStrictEqual(captures, ['a/b.css']);
  assert.strictEqual(trie.match('/static/', captures), 'static');
  assert.deepStrictEqual(captures, ['']);
  assert.strictEqual(trie.match('/static', captures), undefined);
  assert.strictEqual(trie.match('/static/robots.txt', captures), 'robots');
  assert.strictEqual(trie.match('/v:version'), 'not a parameter');
  assert.strictEqual(trie.match('/v2'), undefined);
  assert.strictEqual(trie.match(''), undefined);
  assert.strictEqual(trie.match('users'), undefined);
  // Without captures.
  assert.strictEqual(trie.match('/users/42'), 'show');

  // The captures array is overwritten, and only resized when needed.
  const reused = ['x', 'y', 'z'];
  trie.match('/users/1', reused);
  assert.deepStrictEqual(reused, ['1']);
  trie.match('/users', reused);
  assert.deepStrictEqual(reused, []);

  assert.deepStrictEqual(trie.lookup('/users/7/edit'), {
    pattern: '/users/:id/edit',
    value: 'edit',
    params: params({ id: '7' }),
  });
  assert.deepStrictEqual(trie.lookup('/static/a'), {
    pattern: '/static/*',
    value: 'static',
    params: params({ '*': 'a' }),
  });
  assert.deepStrictEqual(trie.lookup('/users'), {
    pattern: '/users',
    value: 'list',
    params: params({}),
  });
  assert.strictEqual(trie.lookup('/nope'), undefined);

  assert.deepStrictEqual(trie.matchAll('/users/new/x'), [['/:a/:b/x', 'ab']]);
  assert.deepStrictEqual(trie.matchAll('/users/new'),
                         [['/users/new', 'new'], ['/users/:id', 'show']]);
  assert.deepStrictEqual(trie.matchAll('/static/robots.txt'), [
    ['/static/robots.txt', 'robots'],
    ['/static/*', 'static'],
  ]);
  assert.deepStrictEqual(trie.matchAll('/nope'), []);
}

{
  // A pattern of the same shape as another one conflicts with it.
  const trie = new PatternTrie();
  trie.set('/users/:id', 1);
  assert.throws(() => trie.set('/users/:name', 2), {
    code: 'ERR_INVALID_ARG_VALUE',
    message: /conflicts with the pattern '\/users\/:id'/,
  });
  assert.strictEqual(trie.size, 1);
  assert.strictEqual(trie.has('/users/:name'), false);
  assert.strictEqual(trie.match('/users/9'), 1);
  // Setting the same pattern again replaces its value.
  trie.set('/users/:id', 3);
  assert.strictEqual(trie.match('/users/9'), 3);
  assert.strictEqual(trie.size, 1);
  trie.delete('/users/:id');
  trie.set('/users/:name', 2);
  assert.deepStrictEqual(trie.lookup('/users/9').params, params({ name: '9' }));
}

{
  // MQTT syntax.
  const trie = new PatternTrie(undefined, { syntax: 'mqtt' });
  trie.set('sport/#', 1)
    .set('sport/tennis/+', 2)
    .set('sport/+/player1', 3)
    .set('#', 4)
    .set('+/+', 5);
  const names = (path) => trie.matchAll(path).map((entry) => entry[0]);
  assert.deepStrictEqual(names('sport/tennis/player1'),
                         ['sport/tennis/+', 'sport/+/player1', 'sport/#', '#']);
  // '#' also matches the parent level, and levels can be empty.
  assert.deepStrictEqual(names('sport'), ['sport/#', '#']);
  assert.deepStrictEqual(names('sport/'), ['sport/#', '+/+', '#']);
  assert.deepStrictEqual(names('/'), ['+/+', '#']);
  assert.deepStrictEqual(names(''), ['#']);

  const captures = [];
  assert.strictEqual(trie.match('sport', captures), 1);
  assert.deepStrictEqual(captures, [undefined]);
  assert.strictEqual(trie.match('sport/a/b', captures), 1);
  assert.deepStrictEqual(captures, ['a/b']);
  assert.strictEqual(trie.match('sport/tennis/x', captures), 2);
  assert.deepStrictEqual(captures, ['x']);
  assert.strictEqual(trie.match('a/', captures), 5);
  assert.deepStrictEqual(captures, ['a', '']);
  assert.deepStrictEqual(trie.lookup('sport/x/player1'), {
    pattern: 'sport/+/player1',
    value: 3,
    params: params({ 0: 'x' }),
  });
  assert.deepStrictEqual(trie.lookup('sport').params,
                         params({ '#': undefined }));

  // Deleting 'sport/#' also removes its zero-level match.
  trie.delete('sport/#');
  assert.deepStrictEqual(names('sport'), ['#']);
  trie.delete('#');
  assert.strictEqual(trie.match('sport'), undefined);
  trie.set('sport/#', 6);
  assert.strictEqual(trie.match('sport'), 6);
  trie.set('sport', 7);
  assert.deepStrictEqual(names('sport'), ['sport', 'sport/#']);

  // After a single wildcard.
  const nested = new PatternTrie(undefined, { syntax: 'mqtt' });
  nested.set('+/#', 1).set('a/+/b/#', 2);
  assert.strictEqual(nested.match('x'), 1);
  assert.deepStrictEqual(nested.matchAll('a/x/b').map((entry) => entry[0]),
                         ['a/+/b/#', '+/#']);

  const dots = new PatternTrie(undefined, { syntax: 'mqtt', separator: '.' });
  dots.set('user.+.created', 'x');
  assert.strictEqual(dots.match('user.42.created', captures), 'x');
  assert.deepStrictEqual(captures, ['42']);
  assert.strictEqual(dots.match('user/42/created'), undefined);
}

{
  // The Map-like methods and iteration, in insertion order.
  const trie = new PatternTrie();
  trie.set('/b', 1).set('/a/:id', 2).set('/c/*', 3);
  assert.strictEqual(trie.get('/a/:id'), 2);
  assert.strictEqual(trie.get('/a/:x'), undefined);
  assert.strictEqual(trie.has('/c/*'), true);
  assert.strictEqual(trie.has('/c'), false);
  trie.set('/b', 4);
  assert.deepStrictEqual([...trie], [['/b', 4], ['/a/:id', 2], ['/c/*', 3]]);
  assert.deepStrictEqual([...trie.keys()], ['/b', '/a/:id', '/c/*']);
  assert.deepStrictEqual([...trie.values()], [4, 2, 3]);
  assert.strictEqual(trie[Symbol.iterator], trie.entries);
  const seen = [];
  const thisArg = {};
  trie.forEach(function(value, pattern, self) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(self, trie);
    seen.push([pattern, value]);
  }, thisArg);
  assert.deepStrictEqual(seen, [...trie]);

  assert.strictEqual(trie.delete('/a/:id'), true);
  assert.strictEqual(trie.delete('/a/:id'), false);
  assert.strictEqual(trie.match('/a/1'), undefined);
  assert.strictEqual(trie.size, 2);

  // Iterators and forEach() are live, as for Map.
  const iterator = trie.keys();
  assert.strictEqual(iterator.next().value, '/b');
  trie.delete('/c/*');
  trie.set('/d', 5);
  assert.deepStrictEqual([...iterator], ['/d']);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  const visited = [];
  trie.forEach((value, pattern) => {
    visited.push(pattern);
    if (pattern === '/b') trie.set('/e', 6);
  });
  assert.deepStrictEqual(visited, ['/b', '/d', '/e']);

  // clear() ends iterators.
  const pending = trie.values();
  pending.next();
  trie.clear();
  assert.strictEqual(trie.size, 0);
  assert.deepStrictEqual(pending.next(), { value: undefined, done: true });
  assert.strictEqual(trie.match('/b'), undefined);
  trie.set('/b', 7);
  assert.strictEqual(trie.match('/b'), 7);

  const iteratorPrototype = Object.getPrototypeOf(trie.entries());
  assert.strictEqual(iteratorPrototype[Symbol.toStringTag],
                     'PatternTrie Iterator');
  assert.strictEqual(typeof iteratorPrototype.map, 'function');
  assert.strictEqual(Object.prototype.toString.call(trie),
                     '[object PatternTrie]');
}

{
  // inspect().
  const trie = new PatternTrie();
  assert.strictEqual(inspect(trie), 'PatternTrie(0) {}');
  trie.set('/a/:id', 1).set('/b', { x: 1 });
  assert.strictEqual(inspect(trie),
                     "PatternTrie(2) { '/a/:id' => 1, '/b' => { x: 1 } }");
  assert.strictEqual(inspect({ trie }, { depth: 0 }), '{ trie: [PatternTrie] }');
  assert.strictEqual(inspect(trie, { maxArrayLength: 1 }),
                     "PatternTrie(2) { '/a/:id' => 1, ... 1 more item }");
}

{
  // Case folding.
  assert.throws(() => new PatternTrie(undefined, { caseFolding: 'full' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  for (const separator of ['a', 'Z']) {
    assert.throws(
      () => new PatternTrie(undefined, { separator, caseFolding: 'ascii',
                                         syntax: () => [] }),
      { code: 'ERR_INVALID_ARG_VALUE', message: /must not be a letter/ });
  }
  assert.strictEqual(new PatternTrie().caseFolding, 'none');
  const trie = new PatternTrie(undefined, { caseFolding: 'ascii' });
  assert.strictEqual(trie.caseFolding, 'ascii');
  trie.set('/Users/:id', 1).set('/static/*', 2).set('/caf\u00e9', 3);
  const captures = [];
  // Literals match in either case, and captures keep the case of the path.
  assert.strictEqual(trie.match('/USERS/AbC', captures), 1);
  assert.deepStrictEqual(captures, ['AbC']);
  assert.deepStrictEqual(trie.lookup('/STATIC/A/B').params,
                         params({ '*': 'A/B' }));
  assert.deepStrictEqual(trie.matchAll('/uSeRs/X'), [['/Users/:id', 1]]);
  // Only ASCII letters are folded.
  assert.strictEqual(trie.match('/CAF\u00e9'), 3);
  assert.strictEqual(trie.match('/caf\u00c9'), undefined);
  // Patterns that differ only in case have the same shape.
  assert.throws(() => trie.set('/users/:id', 4),
                { message: /conflicts with the pattern '\/Users\/:id'/ });
  // Keys keep their case.
  assert.deepStrictEqual([...trie.keys()],
                         ['/Users/:id', '/static/*', '/caf\u00e9']);
}

{
  // A syntax function.
  const syntax = (pattern) => [pattern];
  const trie = new PatternTrie(undefined, { syntax });
  assert.strictEqual(trie.syntax, syntax);
  trie.set('/a:b*', 1);
  assert.strictEqual(trie.match('/a:b*'), 1);
  // The wildcards of the built-in syntaxes can be separators.
  new PatternTrie(undefined, { syntax, separator: ':' });

  function invalid(tokens, code, message) {
    const t = new PatternTrie(undefined, { syntax: () => tokens });
    assert.throws(() => t.set('x', 1), message ? { code, message } : { code });
    assert.strictEqual(t.size, 0);
  }
  const property = 'ERR_INVALID_RETURN_PROPERTY_VALUE';
  invalid('x', 'ERR_INVALID_RETURN_VALUE');
  invalid([1], property, /"\[0\]"/);
  invalid([null], property);
  invalid([{ type: 'single' }], property, /"\[0\]\.type"/);
  invalid([{ type: 'param' }], property, /"\[0\]\.name"/);
  invalid(['/', { type: 'param', name: 1 }], property, /"\[1\]\.name"/);
  invalid([{ type: 'param', name: 'a', names: ['b'], pattern: /(b)/ }],
          property, /"\[0\]\.name"/);
  invalid([{ type: 'param', names: [], pattern: /x/ }], property,
          /"\[0\]\.names"/);
  invalid([{ type: 'param', names: [1], pattern: /(x)/ }], property,
          /"\[0\]\.names\[0\]"/);
  invalid([{ type: 'param', names: ['a'] }], 'ERR_INVALID_ARG_VALUE',
          /with 1 names, which needs a pattern with as many capture groups/);
  invalid([{ type: 'param', names: ['a', 'b'], pattern: /(a)/ }],
          'ERR_INVALID_ARG_VALUE', /with 2 names/);
  invalid([{ type: 'param', name: 'a', pattern: 'x' }], property,
          /"\[0\]\.pattern"/);
  for (const minLength of [-1, 1.5, '1', Infinity]) {
    invalid([{ type: 'param', name: 'a', minLength }], property,
            /"\[0\]\.minLength"/);
  }
  for (const maxLength of [-1, 0.5, null]) {
    invalid([{ type: 'param', name: 'a', maxLength }], property,
            /"\[0\]\.maxLength"/);
  }
  invalid([{ type: 'param', name: 'a', minLength: 3, maxLength: 2 }], property,
          /"\[0\]\.maxLength"/);
  for (const priority of [0.5, 2 ** 31, '1']) {
    invalid([{ type: 'param', name: 'a', priority }], property,
            /"\[0\]\.priority"/);
  }
  invalid([{ type: 'param', name: 'a' }, '/', { type: 'param', name: 'a' }],
          'ERR_INVALID_ARG_VALUE', /has two parameters named 'a'/);
  invalid([{ type: 'param', names: ['a', 'a'], pattern: /(\w)(\w)/ }],
          'ERR_INVALID_ARG_VALUE', /has two parameters named 'a'/);
  invalid([{ type: 'tail', name: 'a' }, '/'], 'ERR_INVALID_ARG_VALUE',
          /can only have a tail wildcard at the end/);
  invalid([{ type: 'tail' }], property, /"\[0\]\.name"/);
  invalid([{ type: 'tail', name: 'a', minSegments: 2 }], property,
          /"\[0\]\.minSegments"/);
  invalid(['/a', { type: 'tail', name: 'a', minSegments: 0 }],
          'ERR_INVALID_ARG_VALUE', /minSegments of 0/);
  invalid([{ type: 'param', name: 'p' }, { type: 'tail', name: 't',
                                           minSegments: 0 }],
          'ERR_INVALID_ARG_VALUE', /minSegments of 0/);
}

{
  // Parameter tokens.
  const tokens = new Map();
  const trie = new PatternTrie(undefined, { syntax: (key) => tokens.get(key) });
  const add = (key, parsed, value = key) => {
    tokens.set(key, parsed);
    trie.set(key, value);
  };
  const captures = [];
  // A parameter matches the rest of the segment, which can start after a
  // literal in the same segment.
  add('file', ['/file.', { type: 'param', name: 'ext' }]);
  assert.strictEqual(trie.match('/file.tar.gz', captures), 'file');
  assert.deepStrictEqual(captures, ['tar.gz']);
  assert.strictEqual(trie.match('/file.', captures), undefined);
  // A pattern must match the text, but is not anchored, and with a name the
  // whole text is captured.
  add('digits', ['/d/', { type: 'param', name: 'n', pattern: /\d/ }]);
  assert.strictEqual(trie.match('/d/a1b', captures), 'digits');
  assert.deepStrictEqual(captures, ['a1b']);
  assert.strictEqual(trie.match('/d/ab', captures), undefined);
  // With names, the capture groups are the captures, and a group that does
  // not take part captures undefined.
  add('range', ['/r/', { type: 'param', names: ['from', 'to'],
                         pattern: /^(\d+)(?:-(\d+))?$/ }]);
  assert.strictEqual(trie.match('/r/1-20', captures), 'range');
  assert.deepStrictEqual(captures, ['1', '20']);
  assert.deepStrictEqual(trie.lookup('/r/7').params,
                         params({ from: '7', to: undefined }));
  // The length bounds apply to each capture.
  add('short', ['/s/', { type: 'param', names: ['a', 'b'], pattern: /^(.*)-(.*)$/,
                         maxLength: 2 }]);
  assert.strictEqual(trie.match('/s/ab-cd', captures), 'short');
  assert.strictEqual(trie.match('/s/abc-d', captures), undefined);
  add('empty', ['/e/', { type: 'param', name: 'x', minLength: 0 }, '/end']);
  assert.strictEqual(trie.match('/e//end', captures), 'empty');
  assert.deepStrictEqual(captures, ['']);
  add('bounded', ['/b/', { type: 'param', name: 'x', minLength: 2,
                           maxLength: 3 }]);
  assert.strictEqual(trie.match('/b/a'), undefined);
  assert.strictEqual(trie.match('/b/abc'), 'bounded');
  assert.strictEqual(trie.match('/b/abcd'), undefined);
  // The pattern is copied without the g and y flags, so neither its
  // lastIndex nor later changes to it matter.
  const global = /^[a-z]+$/gy;
  add('global', ['/g/', { type: 'param', name: 'w', pattern: global }]);
  global.lastIndex = 5;
  global.compile('^\\d+$');
  for (let i = 0; i < 3; i++) assert.strictEqual(trie.match('/g/abc'), 'global');
  assert.strictEqual(trie.match('/g/123'), undefined);
  // A tail can start inside a segment.
  add('tail', ['/t', { type: 'tail', name: 'rest' }]);
  assert.strictEqual(trie.match('/tea/pot', captures), 'tail');
  assert.deepStrictEqual(captures, ['ea/pot']);
}

{
  // The order of parameters: higher priority first, then those with a
  // pattern, then the order in which they were added.
  const tokens = new Map();
  const trie = new PatternTrie(undefined, { syntax: (key) => tokens.get(key) });
  const add = (key, param) => {
    tokens.set(key, ['/', param]);
    trie.set(key, key);
  };
  add('plain', { type: 'param', name: 'x' });
  add('letters', { type: 'param', name: 'x', pattern: /^[a-z]+$/ });
  add('any', { type: 'param', name: 'x', pattern: /\S/ });
  add('json', { type: 'param', name: 'x', pattern: /\.json$/, priority: 5 });
  add('negative', { type: 'param', name: 'x', priority: -1 });
  assert.deepStrictEqual(trie.matchAll('/a.json').map((e) => e[0]),
                         ['json', 'any', 'plain', 'negative']);
  assert.deepStrictEqual(trie.matchAll('/abc').map((e) => e[0]),
                         ['letters', 'any', 'plain', 'negative']);
  assert.strictEqual(trie.match('/abc'), 'letters');
  // A parameter that is removed and added again goes after the others of
  // its kind.
  trie.delete('letters');
  add('letters2', { type: 'param', name: 'x', pattern: /^[a-z]+$/ });
  assert.strictEqual(trie.match('/abc'), 'any');
  // Parameters that match alike are one node, so patterns that use them
  // conflict, whatever the names.
  tokens.set('plain2', ['/', { type: 'param', name: 'y' }]);
  assert.throws(() => trie.set('plain2', 1),
                { message: /conflicts with the pattern 'plain'/ });
  tokens.set('letters3', ['/', { type: 'param', name: 'y',
                                 pattern: new RegExp('^[a-z]+$') }]);
  assert.throws(() => trie.set('letters3', 1),
                { message: /conflicts with the pattern 'letters2'/ });
  // Different flags, bounds or priorities make different parameters.
  for (const [key, param] of [
    ['i', { type: 'param', name: 'y', pattern: /^[a-z]+$/i }],
    ['min', { type: 'param', name: 'y', minLength: 0 }],
    ['max', { type: 'param', name: 'y', maxLength: 10 }],
    ['priority', { type: 'param', name: 'y', priority: 1 }],
  ]) {
    add(key, param);
  }
  assert.strictEqual(trie.size, 9);
}

{
  // select.
  const trie = new PatternTrie();
  trie.set('/users/new', 'new').set('/users/:id', 'show').set('/users/*', 'all');
  const calls = [];
  const captures = [];
  const value = trie.match('/users/new', captures, function(v, pattern) {
    calls.push([this, v, pattern]);
    return v === 'show' ? 42 : undefined;
  });
  assert.strictEqual(value, 42);
  assert.deepStrictEqual(captures, ['new']);
  assert.deepStrictEqual(calls, [[undefined, 'new', '/users/new'],
                                 [undefined, 'show', '/users/:id']]);
  // Null and other values accept, and undefined rejects.
  assert.strictEqual(trie.match('/users/new', [], () => null), null);
  assert.strictEqual(trie.match('/users/new', [], () => undefined), undefined);
  assert.deepStrictEqual(trie.lookup('/users/x/y', (v) => `<${v}>`), {
    pattern: '/users/*', value: '<all>', params: params({ '*': 'x/y' }),
  });
  assert.strictEqual(trie.lookup('/users/x', () => undefined), undefined);

  // A select function can match paths, in this trie and others, without
  // changing the captures of the match that called it.
  const other = new PatternTrie(undefined, {
    syntax: () => ['/', { type: 'param', names: ['a', 'b', 'c'],
                          pattern: /^(\w)(\w)(\w)$/ }],
  });
  other.set('abc', 'abc');
  const nested = trie.match('/users/7', captures, common.mustCall((v) => {
    assert.strictEqual(trie.match('/users/9/z', []), 'all');
    assert.strictEqual(other.match('/xyz', []), 'abc');
    assert.strictEqual(trie.match('/users/8', [], () => 'inner'), 'inner');
    return v;
  }));
  assert.strictEqual(nested, 'show');
  assert.deepStrictEqual(captures, ['7']);
  assert.strictEqual(trie.match('/users/x/y', captures, (v) => {
    other.match('/xyz', []);
    return v;
  }), 'all');
  assert.deepStrictEqual(captures, ['x/y']);

  // The select function is also asked about a tail that matches no levels.
  const mqtt = new PatternTrie(undefined, { syntax: 'mqtt' });
  mqtt.set('sport', 0).set('sport/#', 1).set('+', 2);
  const asked = [];
  assert.strictEqual(mqtt.match('sport', captures, (v) => {
    asked.push(v);
    return v === 2 ? 'plus' : undefined;
  }), 'plus');
  assert.deepStrictEqual(asked, [0, 1, 2]);
  assert.deepStrictEqual(captures, ['sport']);
  assert.strictEqual(mqtt.match('sport', captures, (v) => (v === 1 ? v : undefined)), 1);
  assert.deepStrictEqual(captures, [undefined]);

  // A trie cannot be changed while a select function runs, and a select
  // function that throws leaves the trie usable.
  for (const change of [
    () => trie.set('/x', 1),
    () => trie.set('/users/new', 1),
    () => trie.delete('/users/new'),
    () => trie.clear(),
  ]) {
    trie.match('/users/1', [], common.mustCall(() => {
      assert.throws(change, { code: 'ERR_INVALID_STATE' });
      return 1;
    }));
  }
  assert.throws(() => trie.match('/users/1', [], () => {
    throw new Error('boom');
  }), { message: 'boom' });
  trie.set('/x', 1);
  assert.strictEqual(trie.size, 4);
  // Reading is allowed.
  trie.match('/users/1', [], () => [...trie.keys()]);
}

// A naive model: each pattern is matched segment by segment, and match()
// returns the matching pattern whose segment kinds come first, comparing them
// at the first position where they differ, and a pattern that ends first
// before a longer one. The kinds are in the order in which PatternTrie tries
// them: literal, then the parameters by priority, then tail.
const kLiteral = 0;
const kWord = 1;    // Custom syntax '{w}': letters, priority 2.
const kDigits = 2;  // Custom syntax '{d}': digits, priority 1.
const kSingle = 3;  // ':name' or '+'.
const kTail = 4;    // '*' or '#'.

// A custom syntax, split by sep, with the segments above.
function customSyntax(sep) {
  return (pattern) => {
    const tokens = [];
    pattern.split(sep).forEach((segment, k) => {
      if (k > 0) tokens.push(sep);
      if (segment === '*') {
        tokens.push({ type: 'tail', name: 'rest' });
      } else if (segment[0] === ':') {
        tokens.push({ type: 'param', name: `p${k}` });
      } else if (segment === '{d}') {
        tokens.push({ type: 'param', name: `p${k}`, pattern: /^\d+$/,
                      priority: 1 });
      } else if (segment === '{w}') {
        tokens.push({ type: 'param', name: `p${k}`, pattern: /^[a-z]+$/,
                      priority: 2 });
      } else {
        tokens.push(segment);
      }
    });
    return tokens;
  };
}

function fold(text) {
  return text.replace(/[A-Z]/g, (c) => c.toLowerCase());
}

function compile(pattern, syntax, sep, folding) {
  return pattern.split(sep).map((segment) => {
    if (syntax === 'mqtt') {
      if (segment === '+') return { kind: kSingle };
      if (segment === '#') return { kind: kTail };
    } else {
      if (segment === '*') return { kind: kTail };
      if (segment[0] === ':') return { kind: kSingle };
      if (syntax === 'custom') {
        if (segment === '{d}') return { kind: kDigits };
        if (segment === '{w}') return { kind: kWord };
      }
    }
    return { kind: kLiteral, text: folding ? fold(segment) : segment };
  });
}

// Returns the captures of the match of the compiled pattern, or null.
function naiveMatch(compiled, path, syntax, sep, folding) {
  const segments = path.split(sep);
  const captures = [];
  for (let i = 0; i < compiled.length; i++) {
    const { kind, text } = compiled[i];
    if (kind === kTail) {
      if (i < segments.length) {
        captures.push(segments.slice(i).join(sep));
        return captures;
      }
      if (syntax === 'mqtt' && i === segments.length) {
        captures.push(undefined);
        return captures;
      }
      return null;
    }
    if (i >= segments.length) return null;
    const segment = segments[i];
    if (kind === kLiteral) {
      if ((folding ? fold(segment) : segment) !== text) return null;
      continue;
    }
    if (kind === kDigits && !/^\d+$/.test(segment)) return null;
    if (kind === kWord && !/^[a-z]+$/.test(segment)) return null;
    if (segment === '' && syntax !== 'mqtt') return null;
    captures.push(segment);
  }
  return compiled.length === segments.length ? captures : null;
}

function comparePriority(a, b) {
  const n = Math.min(a.length, b.length);
  for (let i = 0; i < n; i++) {
    if (a[i].kind !== b[i].kind) return a[i].kind - b[i].kind;
  }
  return a.length - b.length;
}

function shape(compiled) {
  return compiled.map(({ kind, text }) =>
    (kind === kLiteral ? `L${text}` : `${kind}`)).join('\0');
}

function checkModel(trie, model, paths, syntax, folding) {
  const sep = trie.separator;
  assert.deepStrictEqual([...trie.keys()], [...model.keys()]);
  for (const path of paths) {
    const matches = [];
    for (const [pattern, { compiled, value }] of model) {
      const captures = naiveMatch(compiled, path, syntax, sep, folding);
      if (captures !== null) matches.push({ pattern, compiled, value, captures });
    }
    matches.sort((a, b) => comparePriority(a.compiled, b.compiled));
    assert.deepStrictEqual(
      trie.matchAll(path),
      matches.map(({ pattern, value }) => [pattern, value]),
      `matchAll(${inspect(path)})`);
    const captures = [];
    const value = trie.match(path, captures);
    if (matches.length === 0) {
      assert.strictEqual(value, undefined);
      assert.strictEqual(trie.lookup(path), undefined);
    } else {
      assert.strictEqual(value, matches[0].value, `match(${inspect(path)})`);
      assert.deepStrictEqual(captures, matches[0].captures,
                             `captures of ${inspect(path)}`);
      assert.strictEqual(trie.lookup(path).pattern, matches[0].pattern);
      // A select function that rejects the first match gets the next one.
      if (matches.length > 1) {
        const seen = [];
        const selected = trie.match(path, captures, (v, pattern) => {
          seen.push(pattern);
          return seen.length === 1 ? undefined : `selected ${v}`;
        });
        assert.deepStrictEqual(seen, [matches[0].pattern, matches[1].pattern]);
        assert.strictEqual(selected, `selected ${matches[1].value}`);
        assert.deepStrictEqual(captures, matches[1].captures);
      }
    }
  }
}

function randomCheck(syntax, sep, seed, caseFolding = 'none') {
  let state = seed;
  const random = (n) => {
    state = (state * 1103515245 + 12345) & 0x7fffffff;
    return state % n;
  };
  const folding = caseFolding === 'ascii';
  const words = ['', 'a', 'b', 'ab', 'abc', 'ba', 'a.b', '1', '42', 'a1'];
  if (folding) words.push('A', 'Ab', 'aB');
  const singles = syntax === 'mqtt' ? ['+'] :
    syntax === 'custom' ? [':', '{d}', '{w}'] : [':'];
  const tail = syntax === 'mqtt' ? '#' : '*';
  const randomPattern = () => {
    const count = 1 + random(4);
    const segments = [];
    for (let i = 0; i < count; i++) {
      const r = random(10);
      if (r < 3) {
        const single = singles[random(singles.length)];
        segments.push(single === ':' ? `:p${i}` : single);
      } else if (r === 3 && i === count - 1) {
        segments.push(tail);
      } else {
        segments.push(words[random(words.length)]);
      }
    }
    return segments.join(sep);
  };
  const randomPath = () => {
    const count = random(5);
    const segments = [];
    for (let i = 0; i < count; i++) segments.push(words[random(words.length)]);
    return segments.join(sep);
  };

  const trie = new PatternTrie(undefined, {
    syntax: syntax === 'custom' ? customSyntax(sep) : syntax,
    separator: sep,
    caseFolding,
  });
  const model = new Map();
  const shapes = new Map();
  const paths = [];
  for (let i = 0; i < 300; i++) paths.push(randomPath());
  for (let round = 0; round < 4; round++) {
    for (let i = 0; i < 60; i++) {
      const pattern = randomPattern();
      const compiled = compile(pattern, syntax, sep, folding);
      const key = shape(compiled);
      const other = shapes.get(key);
      if (other !== undefined && other !== pattern) {
        assert.throws(() => trie.set(pattern, i), {
          message: /conflicts with the pattern/,
        });
        continue;
      }
      trie.set(pattern, i);
      if (model.has(pattern)) {
        model.get(pattern).value = i;
      } else {
        model.set(pattern, { compiled, value: i });
      }
      shapes.set(key, pattern);
    }
    checkModel(trie, model, paths, syntax, folding);
    for (const pattern of [...model.keys()]) {
      if (random(3) === 0) {
        assert.strictEqual(trie.delete(pattern), true);
        shapes.delete(shape(model.get(pattern).compiled));
        model.delete(pattern);
      }
    }
    checkModel(trie, model, paths, syntax, folding);
  }
  assert.strictEqual(trie.size, model.size);
}

for (let seed = 1; seed <= 20; seed++) {
  randomCheck('path', '/', seed);
  randomCheck('mqtt', '/', seed);
  randomCheck('path', '.', seed);
  randomCheck('custom', '/', seed);
  randomCheck('path', '/', seed, 'ascii');
  randomCheck('custom', '.', seed, 'ascii');
}

{
  // In MQTT syntax, a pattern that starts with a wildcard does not match a
  // topic that starts with '$'.
  const trie = new PatternTrie([
    ['#', 1], ['+/uptime', 2], ['$SYS/#', 3], ['$SYS/+', 4],
  ], { syntax: 'mqtt' });
  assert.deepStrictEqual(trie.matchAll('$SYS/uptime'),
                         [['$SYS/+', 4], ['$SYS/#', 3]]);
  assert.strictEqual(trie.match('$SYS/uptime'), 4);
  assert.deepStrictEqual({ ...trie.lookup('$SYS/a/b').params }, { '#': 'a/b' });
  assert.strictEqual(trie.match('$SYS'), 3);
  assert.strictEqual(trie.match('$other/uptime'), undefined);
  assert.strictEqual(trie.match('$other', undefined, (value) => value), undefined);
  assert.deepStrictEqual(trie.matchAll('$other'), []);
  // Only at the start of the topic.
  assert.strictEqual(trie.match('a/$SYS'), 1);
  // Other syntaxes have no such rule.
  assert.strictEqual(new PatternTrie([['*', 1]]).match('$a'), 1);
}
