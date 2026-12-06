'use strict';

const common = require('../common');
const assert = require('node:assert');

common.expectWarning(
  'ExperimentalWarning',
  'node:formats/json is an experimental feature and might change at any time');

const json = require('node:formats/json');

assert.throws(() => require('formats/json'), { code: 'MODULE_NOT_FOUND' });
assert.strictEqual(json.parse.length, 2);

// Plain JSON.
assert.deepStrictEqual(json.parse('{"a": [1, true, null, "x"]}'),
                       { a: [1, true, null, 'x'] });
assert.strictEqual(json.parse('1'), 1);

// Comments and trailing commas.
assert.deepStrictEqual(json.parse(`
  // A line comment.
  {
    /* A block
       comment. */
    "a": [1, 2, /* inline */ 3,],
    "b": { "c": "// not a comment", "d": "/* nor this */", }, // trailing
    "e": "\\"//",
  }
`), {
  a: [1, 2, 3],
  b: { c: '// not a comment', d: '/* nor this */' },
  e: '"//',
});

// Two-byte strings.
assert.deepStrictEqual(json.parse('{"\u4e2d": "\u00e9", /* \u4e2d */}'),
                       { '\u4e2d': '\u00e9' });
assert.strictEqual(json.parse('"\ud800" // lone surrogate'), '\ud800');

// The reviver is passed through to JSON.parse().
assert.deepStrictEqual(
  json.parse('{"a": 1, /* x */ "b": 2,}', (key, value) =>
    (typeof value === 'number' ? value * 10 : value)),
  { a: 10, b: 20 });
assert.deepStrictEqual(
  json.parse('[1.0, // x\n 2,]', function(key, value, context) {
    return typeof value === 'number' ? context.source : value;
  }),
  ['1.0', '2']);

// A reviver that is not a function is ignored, as by JSON.parse().
assert.deepStrictEqual(json.parse('[1, /* x */]', 1), [1]);
assert.deepStrictEqual(json.parse('[1, /* x */]', null), [1]);

// The text is converted to a string like JSON.parse() does.
assert.strictEqual(json.parse(12), 12);
assert.deepStrictEqual(json.parse({ toString() { return '[1, /* x */]'; } }), [1]);
assert.throws(() => json.parse(Symbol()), TypeError);
assert.throws(() => json.parse(), SyntaxError);

// Invalid input throws a SyntaxError from JSON.parse(), with positions in the
// original text.
for (const text of [
  '[1] /* unterminated',
  '[1] /',
  '[,]',
  '{,}',
  '[1,,]',
  '{"a":,}',
  '{"a": 1 /* x */ "b": 2}',
  '"unterminated',
  '',
]) {
  assert.throws(() => json.parse(text), SyntaxError, text);
}
assert.throws(() => json.parse('/* x */ [1, 2 3]'), {
  name: 'SyntaxError',
  message: /position 14/,
});
