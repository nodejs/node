// Flags: --experimental-jsonc
'use strict';

const common = require('../common');
const assert = require('node:assert');

common.expectWarning(
  'ExperimentalWarning',
  'node:formats/jsonc is an experimental feature and might change at any time');

const jsonc = require('node:formats/jsonc');

assert.throws(() => require('formats/jsonc'), { code: 'MODULE_NOT_FOUND' });
assert.strictEqual(jsonc.parse.length, 2);

// Plain JSON.
assert.deepStrictEqual(jsonc.parse('{"a": [1, true, null, "x"]}'),
                       { a: [1, true, null, 'x'] });
assert.strictEqual(jsonc.parse('1'), 1);

// Comments and trailing commas.
assert.deepStrictEqual(jsonc.parse(`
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
assert.deepStrictEqual(jsonc.parse('{"\u4e2d": "\u00e9", /* \u4e2d */}'),
                       { '\u4e2d': '\u00e9' });
assert.strictEqual(jsonc.parse('"\ud800" // lone surrogate'), '\ud800');

// The reviver is passed through to JSON.parse().
assert.deepStrictEqual(
  jsonc.parse('{"a": 1, /* x */ "b": 2,}', (key, value) =>
    (typeof value === 'number' ? value * 10 : value)),
  { a: 10, b: 20 });
assert.deepStrictEqual(
  jsonc.parse('[1.0, // x\n 2,]', function(key, value, context) {
    return typeof value === 'number' ? context.source : value;
  }),
  ['1.0', '2']);

// A reviver that is not a function is ignored, as by JSON.parse().
assert.deepStrictEqual(jsonc.parse('[1, /* x */]', 1), [1]);
assert.deepStrictEqual(jsonc.parse('[1, /* x */]', null), [1]);

// The text is converted to a string like JSON.parse() does.
assert.strictEqual(jsonc.parse(12), 12);
assert.deepStrictEqual(jsonc.parse({ toString() { return '[1, /* x */]'; } }), [1]);
assert.throws(() => jsonc.parse(Symbol()), TypeError);
assert.throws(() => jsonc.parse(), SyntaxError);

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
  assert.throws(() => jsonc.parse(text), SyntaxError, text);
}
assert.throws(() => jsonc.parse('/* x */ [1, 2 3]'), {
  name: 'SyntaxError',
  message: /position 14/,
});
