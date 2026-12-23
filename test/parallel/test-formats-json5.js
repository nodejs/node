// Flags: --experimental-json5
'use strict';

const common = require('../common');
const assert = require('node:assert');

common.expectWarning(
  'ExperimentalWarning',
  'node:formats/json5 is an experimental feature and might change at any time');

const json5 = require('node:formats/json5');

assert.throws(() => require('formats/json5'), { code: 'MODULE_NOT_FOUND' });
assert.strictEqual(json5.parse.length, 2);
assert.strictEqual(json5.stringify.length, 3);

function invalid(text, message) {
  assert.throws(() => json5.parse(text), {
    name: 'SyntaxError',
    code: 'ERR_INVALID_JSON5',
    message,
  }, text);
}

// The example from https://json5.org/.
assert.deepStrictEqual(json5.parse(`
// comments
{
  unquoted: 'and you can quote me on that',
  singleQuotes: 'I can use "double quotes" here',
  lineBreaks: "Look, Mom! \\
No \\\\n's!",
  hexadecimal: 0xdecaf,
  leadingDecimalPoint: .8675309, andTrailing: 8675309.,
  positiveSign: +1,
  trailingComma: 'in objects', andIn: ['arrays',],
  "backwardsCompatible": "with JSON",
}
`), {
  unquoted: 'and you can quote me on that',
  singleQuotes: 'I can use "double quotes" here',
  lineBreaks: "Look, Mom! No \\n's!",
  hexadecimal: 0xdecaf,
  leadingDecimalPoint: 0.8675309,
  andTrailing: 8675309,
  positiveSign: 1,
  trailingComma: 'in objects',
  andIn: ['arrays'],
  backwardsCompatible: 'with JSON',
});

// Plain JSON.
assert.deepStrictEqual(json5.parse('{"a": [1, true, false, null, "x"]}'),
                       { a: [1, true, false, null, 'x'] });
assert.strictEqual(json5.parse('  1  '), 1);
assert.deepStrictEqual(json5.parse('[]'), []);
assert.deepStrictEqual(json5.parse('{}'), {});

// Numbers.
assert.strictEqual(json5.parse('0x1F'), 31);
assert.strictEqual(json5.parse('-0XaB'), -0xab);
assert.strictEqual(json5.parse('0x1FFFFFFFFFFFFF1'),
                   Number(0x1FFFFFFFFFFFFF1n));
assert.strictEqual(json5.parse(`0x1${'0'.repeat(300)}`), Infinity);
assert.strictEqual(json5.parse('Infinity'), Infinity);
assert.strictEqual(json5.parse('+Infinity'), Infinity);
assert.strictEqual(json5.parse('-Infinity'), -Infinity);
assert(Number.isNaN(json5.parse('NaN')));
assert(Number.isNaN(json5.parse('-NaN')));
assert(Object.is(json5.parse('-0'), -0));
assert(Object.is(json5.parse('-0x0'), -0));
assert.strictEqual(json5.parse('.5e1'), 5);
assert.strictEqual(json5.parse('5.e-1'), 0.5);
assert.strictEqual(json5.parse('1.7976931348623157e308'), Number.MAX_VALUE);
assert.strictEqual(json5.parse('123456789012345678901'),
                   Number('123456789012345678901'));
assert.strictEqual(json5.parse('1e400'), Infinity);

// Strings.
assert.strictEqual(json5.parse(String.raw`'\'\"\\\/\b\f\n\r\t\v\0'`),
                   '\'"\\/\b\f\n\r\t\v\0');
assert.strictEqual(json5.parse(String.raw`'\x41\u00e9\ud83d\ude00\q'`),
                   'A\u00e9\u{1F600}q');
assert.strictEqual(json5.parse('"a\\\r\nb\\\rc\\\u2028d\\\u2029e"'), 'abcde');
assert.strictEqual(json5.parse('"\u2028\u2029\t\x01"'), '\u2028\u2029\t\x01');
assert.strictEqual(json5.parse('"\ud800"'), '\ud800');

// Keys.
assert.deepStrictEqual(
  json5.parse('{$a: 1, _b: 2, c3: 3, \u00e9\u4e2d: 4, \\u0061x: 5, null: 6}'),
  { '$a': 1, '_b': 2, 'c3': 3, '\u00e9\u4e2d': 4, 'ax': 5, 'null': 6 });
// Duplicate keys: the last value wins, as with JSON.parse().
assert.deepStrictEqual(json5.parse('{a: 1, b: 2, a: 3}'), { a: 3, b: 2 });
// __proto__ is an own property.
{
  const value = json5.parse('{__proto__: {x: 1}}');
  assert.strictEqual(Object.getPrototypeOf(value), Object.prototype);
  assert.deepStrictEqual(Object.keys(value), ['__proto__']);
  assert.strictEqual(value.x, undefined);
}

// Whitespace and comments.
assert.deepStrictEqual(
  json5.parse('\ufeff\u00a0\u2028\u3000\v\f[1, /* x */ 2, // y\n]'), [1, 2]);

// Text is converted like JSON.parse() does.
assert.strictEqual(json5.parse(1), 1);
assert.strictEqual(json5.parse({ toString: () => '[1]' })[0], 1);
assert.throws(() => json5.parse(Symbol()), TypeError);

// Reviver.
assert.deepStrictEqual(
  json5.parse('{a: 1, b: [2, NaN], c: "x"}', common.mustCall(function(key, value) {
    assert.strictEqual(typeof this, 'object');
    if (key === 'c') return undefined;
    return typeof value === 'number' ? value * 10 : value;
  }, 6)),
  { a: 10, b: [20, NaN] });
{
  const keys = [];
  json5.parse('{a: {b: 1}, c: [2]}', (key, value) => {
    keys.push(key);
    return value;
  });
  assert.deepStrictEqual(keys, ['b', 'a', '0', 'c', '']);
}

// Invalid text.
invalid('', 'Unexpected end of input (line 1, column 1)');
invalid('{a:1', 'Unexpected end of input (line 1, column 5)');
invalid('[01]', 'Unexpected character \'1\' (line 1, column 3)');
invalid('[1,,]', 'Unexpected character \',\' (line 1, column 4)');
invalid('[,]', 'Unexpected character \',\' (line 1, column 2)');
invalid('{1: 2}', 'Unexpected character \'1\' (line 1, column 2)');
invalid('{a-b: 2}', 'Unexpected character \'-\' (line 1, column 3)');
invalid('{\\u002d: 2}', 'Invalid identifier escape (line 1, column 2)');
invalid('"abc\ndef"', 'Unterminated string (line 1, column 5)');
invalid('\'abc', 'Unterminated string (line 1, column 1)');
invalid('"\\1"', 'Invalid escape (line 1, column 2)');
invalid('"\\01"', 'Invalid escape (line 1, column 2)');
invalid('"\\xZ1"', 'Invalid hexadecimal escape (line 1, column 2)');
invalid('"\\u12"', 'Invalid Unicode escape (line 1, column 2)');
invalid('{\\u00G1: 1}', 'Invalid Unicode escape (line 1, column 2)');
invalid('/* x', 'Unterminated block comment (line 1, column 1)');
invalid('1 / 2', 'Unexpected character \'/\' (line 1, column 3)');
invalid('0x', 'Unexpected end of input (line 1, column 3)');
invalid('1e', 'Unexpected end of input (line 1, column 3)');
invalid('.', 'Unexpected character \'.\' (line 1, column 1)');
invalid('+null', 'Unexpected character \'n\' (line 1, column 2)');
invalid('undefined', 'Unexpected character \'u\' (line 1, column 1)');
invalid('1 2', 'Unexpected character \'2\' (line 1, column 3)');
invalid('\u4e2d', 'Unexpected character U+4E2D (line 1, column 1)');
// Lines and columns count code points and JSON5 line terminators.
invalid('\n\r\n\r\u2028\u2029\u{1F600}x',
        'Unexpected character U+D83D (line 6, column 1)');
invalid('["\u{1F600}", x]', 'Unexpected character \'x\' (line 1, column 7)');
invalid(`${'['.repeat(1001)}${']'.repeat(1001)}`,
        'Nesting too deep (line 1, column 1001)');
json5.parse(`${'['.repeat(1000)}${']'.repeat(1000)}`);

// stringify().
assert.strictEqual(json5.stringify({ 'a': [1, 'x'], 'b c': null, 'd': true }),
                   '{a:[1,\'x\'],\'b c\':null,d:true}');
assert.strictEqual(json5.stringify([NaN, Infinity, -Infinity, -0]),
                   '[NaN,Infinity,-Infinity,0]');
assert.strictEqual(json5.stringify('it\'s'), '"it\'s"');
assert.strictEqual(json5.stringify('a"b'), '\'a"b\'');
assert.strictEqual(json5.stringify('\'"'), '\'\\\'"\'');
assert.strictEqual(json5.stringify('\0\x001\b\f\n\r\t\v\x1f\\\u2028\u2029'),
                   '\'\\0\\x001\\b\\f\\n\\r\\t\\v\\x1f\\\\\\u2028\\u2029\'');
assert.strictEqual(json5.stringify({ '\u00e9\u4e2d': 1, '': 2, '1a': 3 }),
                   '{\u00e9\u4e2d:1,\'\':2,\'1a\':3}');
assert.strictEqual(json5.stringify(undefined), undefined);
assert.strictEqual(json5.stringify(() => {}), undefined);
assert.strictEqual(json5.stringify([undefined, Symbol()]), '[null,null]');
assert.strictEqual(json5.stringify({ a: undefined }), '{}');
assert.strictEqual(
  json5.stringify([new Number(1), new String('s'), new Boolean(false)]),
  '[1,\'s\',false]');
// A BigInt throws as in JSON.stringify(), unless toJSON5() or toJSON()
// replaces it. The replacer runs after them, so a BigInt it returns throws.
{
  const bigIntError = {
    name: 'TypeError',
    message: 'Do not know how to serialize a BigInt',
  };
  assert.throws(() => json5.stringify(1n), bigIntError);
  assert.throws(() => json5.stringify([Object(1n)]), bigIntError);
  assert.strictEqual(
    json5.stringify([Object.assign(Object(1n), { toJSON5: () => 'big' })]),
    '[\'big\']');
  BigInt.prototype.toJSON = function() { return `${this}n`; };
  try {
    assert.strictEqual(json5.stringify({ a: 1n, b: Object(2n) }),
                       '{a:\'1n\',b:\'2n\'}');
    assert.strictEqual(json5.stringify([1n], { quote: '"' }), '["1n"]');
    assert.throws(() => json5.stringify({ a: 1 }, () => 1n), bigIntError);
    assert.throws(() => json5.stringify({ a: 1 }, () => Object(1n)),
                  bigIntError);
  } finally {
    delete BigInt.prototype.toJSON;
  }
}

// Indentation, with trailing commas.
assert.strictEqual(json5.stringify({ a: [1, {}], b: [] }, null, 2),
                   '{\n  a: [\n    1,\n    {},\n  ],\n  b: [],\n}');
assert.strictEqual(json5.stringify([1], null, '\t'), '[\n\t1,\n]');
assert.strictEqual(json5.stringify([1], null, 20), `[\n${' '.repeat(10)}1,\n]`);
assert.strictEqual(json5.stringify([1], null, new Number(1)), '[\n 1,\n]');

// toJSON5() comes before toJSON().
assert.strictEqual(
  json5.stringify({ a: { toJSON5: (key) => `5:${key}`, toJSON: () => 'no' },
                    b: { toJSON: (key) => `j:${key}` } }),
  '{a:\'5:a\',b:\'j:b\'}');

// Replacers and options.
assert.strictEqual(
  json5.stringify({ a: 1, b: 2, c: { a: 3 } }, ['a', 'c']), '{a:1,c:{a:3}}');
assert.strictEqual(
  json5.stringify({ a: 1, b: 'x' }, common.mustCall(function(key, value) {
    assert.strictEqual(typeof this, 'object');
    return typeof value === 'number' ? value + 1 : value;
  }, 3)),
  '{a:2,b:\'x\'}');
assert.strictEqual(json5.stringify({ 'a b': 'c' }, { quote: '"', space: 1 }),
                   '{\n "a b": "c",\n}');
assert.throws(() => json5.stringify(1, { quote: '`' }),
              { code: 'ERR_INVALID_ARG_VALUE' });

// Cycles.
{
  const value = { a: [] };
  value.a.push(value);
  assert.throws(() => json5.stringify(value), {
    name: 'TypeError',
    message: 'Converting circular structure to JSON5',
  });
}

// Round trips.
for (const value of [
  { 'a': [1, 2.5, -3e-7, 'x\ny', null, true, NaN], 'k-y': { '': '\u2028' } },
  ['\ud800', '\u00e9', '\0', '"\'"'],
]) {
  for (const space of [undefined, 2]) {
    assert.deepStrictEqual(json5.parse(json5.stringify(value, null, space)),
                           value);
  }
}
