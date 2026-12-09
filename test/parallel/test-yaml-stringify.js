// Flags: --experimental-yaml
'use strict';

// Tests yaml.stringify(): how values are visited, and that the output of the
// igname emitter reads back with yaml.parse(). The choice of scalar styles
// is covered by the tests of igname.

require('../common');
const assert = require('assert');
const { parse, stringify } = require('node:formats/yaml');

function roundTrip(value, expected = value) {
  for (const space of [undefined, 0, 1, 2, 9, '    ']) {
    assert.deepStrictEqual(parse(stringify(value, null, space)), expected);
  }
}

// Flow style on one line without space, block style with it.
{
  const config = { name: 'app', ports: [8080, 8443], tls: true };
  assert.strictEqual(stringify(config), '{name: app, ports: [8080, 8443], tls: true}');
  assert.strictEqual(stringify(config, null, 0), stringify(config));
  assert.strictEqual(stringify(config, null, ''), stringify(config));
  assert.strictEqual(stringify(config, null, 2),
                     'name: app\nports:\n  - 8080\n  - 8443\ntls: true\n');
  assert.strictEqual(stringify(config, null, '    '),
                     'name: app\nports:\n    - 8080\n    - 8443\ntls: true\n');
  roundTrip(config);
}

// Scalars at the top level.
assert.strictEqual(stringify('text'), 'text');
assert.strictEqual(stringify('text', null, 2), 'text\n');
assert.strictEqual(stringify(null), 'null');
assert.strictEqual(stringify(true), 'true');
assert.strictEqual(stringify(1.5), '1.5');
assert.strictEqual(stringify([]), '[]');
assert.strictEqual(stringify({}, null, 2), '{}\n');

// Nested and empty collections.
roundTrip({ a: [{ b: [1, [2, 3]], c: { d: null } }, 'x'], e: [[1], [2]], f: [], g: {}, h: [[]], i: [{}] });

// The space argument: at most 9 spaces, only spaces.
assert.strictEqual(stringify({ a: { b: 1 } }, null, 3), 'a:\n   b: 1\n');
assert.strictEqual(stringify({ a: { b: 1 } }, null, 3.9), 'a:\n   b: 1\n');
assert.strictEqual(stringify({ a: { b: 1 } }, null, 20), `a:\n${' '.repeat(9)}b: 1\n`);
assert.strictEqual(stringify({ a: { b: 1 } }, null, ' '.repeat(20)), `a:\n${' '.repeat(9)}b: 1\n`);
assert.strictEqual(stringify({ a: 1 }, null, -1), '{a: 1}');
assert.strictEqual(stringify({ a: 1 }, null, NaN), '{a: 1}');
assert.strictEqual(stringify({ a: 1 }, null, null), '{a: 1}');
assert.throws(() => stringify({}, null, ' \t'), { code: 'ERR_INVALID_ARG_VALUE' });
assert.throws(() => stringify({}, null, true), { code: 'ERR_INVALID_ARG_TYPE' });

// Strings that would read back as another type are quoted.
assert.strictEqual(stringify(['true', 'null', '1.5', '', '~', 'a: b', '#x']),
                   "['true', 'null', '1.5', '', '~', 'a: b', '#x']");
assert.strictEqual(stringify({ script: 'npm ci\nnpm test\n' }, null, 2), 'script: |\n  npm ci\n  npm test\n');
roundTrip(['true', 'False', 'null', '~', '1', '1.5', '0x1f', '.inf', '', ' ', ' lead', 'trail ', 'a: b', 'a #b',
           '#x', '- x', '? x', '[x]', '{x}', '&a', '*a', '!t', '|', '>', "it's", 'say "hi"', '%d', '@x', '`x',
           'a\nb', 'a\nb\n', '\n', 'a\n\n b \n', '\ttab', 'a\rb', 'yes', 'no', '---', '...']);
roundTrip('multi\nline\n');
for (const text of ['\n', '\n\n', 'a\n\n', 'a\nb', '\na', ' a\n', 'a\n ', '[a\n]', 'a\r\n']) {
  roundTrip(text);
  assert.strictEqual(stringify(text), JSON.stringify(text));
}
roundTrip({ text: '\0\x07\b\t\n\v\f\r\x1b\x7f\x85\xa0\u2028\u2029\ufeff\u{1F600}\ufffe\uffff caf\u00e9' });
roundTrip('\ufeffbom');

// Numbers.
assert.strictEqual(stringify([0, -0, 1, -1, 1.5, 1e21, 2 ** 53, Infinity, -Infinity, NaN]),
                   '[0, -0.0, 1, -1, 1.5, 1e+21, 9007199254740992.0, .inf, -.inf, .nan]');
roundTrip([0, -0, 1, -1, 1.5, 1e21, 1e-7, 5e-324, 2 ** 53, 2 ** 53 - 1, -(2 ** 53), 2 ** 63, 2 ** 64,
           Number.MAX_VALUE, 0.1 + 0.2, Infinity, -Infinity, NaN]);

// Boxed primitives and toJSON(), as with JSON.stringify().
assert.strictEqual(
  stringify([new Number(1), new String('s'), new Boolean(false), new Date(0), { toJSON() { return 'j'; } }]),
  "[1, s, false, '1970-01-01T00:00:00.000Z', j]");
assert.strictEqual(stringify({ toJSON(key) { return `key:${key}`; } }), "'key:'");
assert.strictEqual(stringify({ a: { toJSON(key) { return key; } }, b: [{ toJSON(key) { return key; } }] }),
                   "{a: a, b: ['0']}");
{
  const fn = () => {};
  fn.toJSON = () => 42;
  assert.strictEqual(stringify([fn, { fn }]), '[42, {fn: 42}]');
  assert.strictEqual(stringify(fn), '42');
}
{
  const number = new Number(1);
  number.valueOf = () => 2;
  const string = new String('a');
  string.toString = () => 'b';
  assert.strictEqual(stringify([number, string]), '[2, b]');
  assert.strictEqual(stringify({ a: 1, b: 2, 1: 3, 2: 4 }, [number, string]), "{'1': 3, b: 2}");
}
assert.throws(() => stringify({ a: 1n }), { code: 'ERR_INVALID_ARG_VALUE', message: /cannot be a BigInt/ });
assert.throws(() => stringify(Object(1n)), { code: 'ERR_INVALID_ARG_VALUE' });
{
  BigInt.prototype.toJSON = function() { return `${this}n`; };
  try {
    assert.strictEqual(stringify([1n]), "['1n']");
  } finally {
    delete BigInt.prototype.toJSON;
  }
}

// Values without a representation are skipped in mappings, null in sequences.
assert.strictEqual(stringify(undefined), undefined);
assert.strictEqual(stringify(() => {}), undefined);
assert.strictEqual(stringify(Symbol('s')), undefined);
assert.strictEqual(stringify({ a: undefined, b() {}, c: Symbol('s'), d: [undefined, () => {}, Symbol('t')], e: 1 }),
                   '{d: [null, null, null], e: 1}');
// eslint-disable-next-line no-sparse-arrays
assert.strictEqual(stringify([1, , 3]), '[1, null, 3]');
assert.strictEqual(stringify({ [Symbol('k')]: 1 }), '{}');

// Keys are strings, quoted when they would read back as something else.
roundTrip({ '': 1, 'a b': 2, 'true': 3, '1': 4, '?': 5, 'k: v': 6, 'multi\nline': 7, '[x]': 8,
            ['__proto__']: 9, ['x'.repeat(1100)]: 10 });
assert.deepStrictEqual(Object.keys(parse(stringify({ b: 1, a: 2, 1: 3 }))), ['1', 'b', 'a']);

// The replacer.
assert.strictEqual(
  stringify({ a: 1, b: 2, c: { a: 3 } }, (key, value) => (typeof value === 'number' ? value * 2 : value)),
  '{a: 2, b: 4, c: {a: 6}}');
assert.strictEqual(stringify({ a: 1, b: 2 }, (key, value) => (key === 'a' ? undefined : value)), '{b: 2}');
assert.strictEqual(stringify({ a: 1 }, () => undefined), undefined);
{
  const list = [1];
  assert.strictEqual(stringify(list, (key, value) => {
    if (key === '0') list.push(2);
    return value;
  }), '[1]');
  const keys = ['a'];
  Object.defineProperty(keys, 0, { get() { keys.push('b'); return 'a'; } });
  assert.strictEqual(stringify({ a: 1, b: 2 }, keys), '{a: 1}');
}
{
  const withLength = (array, length) => new Proxy(array, {
    get: (target, key) => (key === 'length' ? length : Reflect.get(target, key)),
  });
  assert.strictEqual(stringify(withLength([1, 2], 1.5)), '[1]');
  assert.strictEqual(stringify(withLength([1, 2], NaN)), '[]');
  assert.strictEqual(stringify(withLength([1, 2], -1)), '[]');
  assert.strictEqual(stringify({ a: 1, b: 2 }, withLength(['a', 'b'], 1.5)), '{a: 1}');
}
{
  const holders = [];
  const value = { a: [1] };
  stringify(value, function(key, item) {
    holders.push([this, key]);
    return item;
  });
  assert.deepStrictEqual(holders, [[{ '': value }, ''], [value, 'a'], [value.a, '0']]);
}
assert.strictEqual(stringify({ a: 1, b: 2, c: { a: 3, b: 4 }, 1: 5 }, ['a', 'c', 1, 'a', {}]),
                   "{a: 1, c: {a: 3}, '1': 5}");
assert.strictEqual(stringify({ a: 1, 2: 3 }, [new String('a'), new Number(2)]), "{a: 1, '2': 3}");
assert.strictEqual(stringify([{ a: 1, b: 2 }], ['b']), '[{b: 2}]');
assert.throws(() => stringify({}, 5), { code: 'ERR_INVALID_ARG_TYPE' });
assert.throws(() => stringify({}, 'a'), { code: 'ERR_INVALID_ARG_TYPE' });

// Objects reached more than once get an anchor, so cycles round-trip.
{
  const defaults = { retries: 3 };
  assert.strictEqual(stringify({ web: defaults, worker: defaults }, null, 2),
                     'web: &1\n  retries: 3\nworker: *1\n');
  assert.strictEqual(stringify({ web: defaults, worker: defaults }), '{web: &1 {retries: 3}, worker: *1}');
  const back = parse(stringify({ web: defaults, worker: defaults }));
  assert.strictEqual(back.web, back.worker);

  const cycle = { name: 'x', list: [] };
  cycle.self = cycle;
  cycle.list.push(cycle.list, cycle);
  assert.strictEqual(stringify(cycle), '&1 {name: x, list: &2 [*2, *1], self: *1}');
  for (const space of [0, 2]) {
    const copy = parse(stringify(cycle, null, space));
    assert.strictEqual(copy.self, copy);
    assert.strictEqual(copy.list[0], copy.list);
    assert.strictEqual(copy.list[1], copy);
  }

  // Anchors are numbered in document order, whatever the order of discovery.
  const a = [];
  const b = {};
  assert.strictEqual(stringify([a, b, b, a]), '[&1 [], &2 {}, *2, *1]');
  // Equal but distinct objects, and repeated primitives, are not shared.
  assert.strictEqual(stringify([{}, {}, 'x', 'x']), '[{}, {}, x, x]');
}

// What parse() could not read back throws.
assert.throws(() => stringify('a\ud800'), { code: 'ERR_INVALID_ARG_VALUE', message: /lone surrogate/ });
assert.throws(() => stringify({ a: ['\udc00'] }), { code: 'ERR_INVALID_ARG_VALUE' });
assert.throws(() => stringify({ '\ud83d': 1 }), { code: 'ERR_INVALID_ARG_VALUE' });
assert.strictEqual(stringify('\ud83d\ude00'), '\u{1F600}');
{
  let deep = [];
  for (let i = 1; i < 1000; i++) deep = [deep];
  assert.deepStrictEqual(parse(stringify(deep)), deep);
  assert.throws(() => stringify([deep]), { code: 'ERR_INVALID_ARG_VALUE', message: /deeper than 1000 levels/ });
  assert.throws(() => stringify({ a: deep }, null, 2), { code: 'ERR_INVALID_ARG_VALUE' });
}

// Errors thrown while visiting the value are passed on.
{
  const error = new Error('boom');
  assert.throws(() => stringify({ get a() { throw error; } }), error);
  assert.throws(() => stringify({ toJSON() { throw error; } }), error);
  assert.throws(() => stringify({ a: 1 }, () => { throw error; }), error);
}
