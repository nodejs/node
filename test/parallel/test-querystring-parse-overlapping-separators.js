'use strict';

const common = require('../common');
const assert = require('assert');
const qs = require('querystring');

// A partial match can overlap the start of the actual key/value separator.
assert.deepStrictEqual(qs.parse('a-->b&c->d', '&', '->'),
                       { '__proto__': null, 'a-': 'b', 'c': 'd' });

// The overlapping prefix can be longer than one character.
assert.deepStrictEqual(qs.parse('xaaabv', '&', 'aab'),
                       { __proto__: null, xa: 'v' });

// The first and last characters can match even when the middle differs.
assert.deepStrictEqual(qs.parse('aabaav', '&', 'abaa'),
                       { __proto__: null, a: 'v' });

// Long repeated prefixes with a late match or no match.
assert.deepStrictEqual(
  qs.parse('x' + 'a'.repeat(256) + 'bvalue', '&', 'a'.repeat(32) + 'b'),
  { __proto__: null, ['x' + 'a'.repeat(224)]: 'value' },
);
assert.deepStrictEqual(
  qs.parse('x' + 'a'.repeat(256) + 'c', '&', 'a'.repeat(16) + 'b' + 'a'.repeat(16)),
  { __proto__: null, ['x' + 'a'.repeat(256) + 'c']: '' },
);

// Overlapping pair separator prefixes.
assert.deepStrictEqual(qs.parse('a=--_b=2', '-_'),
                       { '__proto__': null, 'a': '-', 'b': '2' });
assert.deepStrictEqual(qs.parse('a=---_b=2', '--_'),
                       { '__proto__': null, 'a': '-', 'b': '2' });
assert.deepStrictEqual(qs.parse('a=++_b=2', '+_'),
                       { '__proto__': null, 'a': ' ', 'b': '2' });
assert.deepStrictEqual(qs.parse('a=%2D%_b=2', '%_'),
                       { '__proto__': null, 'a': '-', 'b': '2' });
assert.deepStrictEqual(qs.parse('foo-_bar', '-_', '-_'),
                       { __proto__: null, foo: '', bar: '' });

// Interactions and precedence between sep and eq.
assert.deepStrictEqual(qs.parse('a-&b', '&&', '-&'),
                       { __proto__: null, a: 'b' });
assert.deepStrictEqual(qs.parse('a->b', '>', '->'),
                       { '__proto__': null, 'a-': '', 'b': '' });
assert.deepStrictEqual(qs.parse('a->>b', '>>', '->'),
                       { '__proto__': null, 'a-': '', 'b': '' });
assert.deepStrictEqual(qs.parse('a-->b&&c-->d', '&&', '->'),
                       { '__proto__': null, 'a-': 'b', 'c-': 'd' });

// Characters left in the key by a failed match still need decoding.
assert.deepStrictEqual(qs.parse('a++>b', '&', '+>'),
                       { '__proto__': null, 'a ': 'b' });
assert.deepStrictEqual(qs.parse('a%41%41!b', '&', '%41!'),
                       { __proto__: null, aA: 'b' });
assert.deepStrictEqual(qs.parse('a++&b', '&', '+>'),
                       { '__proto__': null, 'a  ': '', 'b': '' });
assert.deepStrictEqual(qs.parse('a%41&b', '&', '%41!'),
                       { __proto__: null, aA: '', b: '' });
assert.deepStrictEqual(qs.parse('a+', '&', '+>'),
                       { '__proto__': null, 'a ': '' });
assert.deepStrictEqual(qs.parse('a-', '&', '->'),
                       { '__proto__': null, 'a-': '' });
assert.deepStrictEqual(qs.parse('x%41x', '&', '41!'),
                       { __proto__: null, xAx: '' });
assert.deepStrictEqual(qs.parse('x%41x', '&', '1!'),
                       { __proto__: null, xAx: '' });
assert.deepStrictEqual(qs.parse('a%2Q%41-->b', '&', '->'),
                       { '__proto__': null, 'a%2QA-': 'b' });
assert.deepStrictEqual(qs.parse('a%%20-->b', '&', '->'),
                       { '__proto__': null, 'a% -': 'b' });
assert.deepStrictEqual(
  qs.parse('a++>b', '&', '+>', { decodeURIComponent: (x) => x }),
  { '__proto__': null, 'a%20': 'b' },
);
assert.deepStrictEqual(
  qs.parse('a++%20-->b', '&', '->', {
    decodeURIComponent: common.mustCall(() => {
      throw new Error('decode failure');
    }, 2),
  }),
  { '__proto__': null, 'a   -': 'b' },
);

// As with single-character separators, '+' interrupts a percent escape in
// the key but is skipped when checking whether the value needs decoding.
assert.deepStrictEqual(qs.parse('%+41é=%+41é', '&&', '='),
                       { '__proto__': null, '% 41é': '% 41\uFFFD' });
assert.deepStrictEqual(qs.parse('a===%4++1é', '&', '==='),
                       { __proto__: null, a: '%4  1\uFFFD' });
assert.deepStrictEqual(qs.parse('a===% 41é', '&', '==='),
                       { __proto__: null, a: '% 41é' });

// Decoding must stop at the field boundary even if the delimiter or the
// next field contains a '+' or a percent escape.
for (const length of [4, 64]) {
  const prefix = 'x'.repeat(length);
  assert.deepStrictEqual(
    qs.parse(`${prefix}+a%41===c+d%42&&e%20===${prefix}+g`, '&&', '==='),
    { '__proto__': null, [`${prefix} aA`]: 'c dB', 'e ': `${prefix} g` },
  );
  assert.deepStrictEqual(
    qs.parse(`${prefix}+=>a+b%41`, '&&', '+=>'),
    { __proto__: null, [prefix]: 'a bA' },
  );
}

// maxKeys edge cases with multi-character separators.
assert.deepStrictEqual(qs.parse('a-->b&c-->d', '&', '->', { maxKeys: 1 }),
                       { '__proto__': null, 'a-': 'b' });
assert.deepStrictEqual(qs.parse('a-->b&c-->d', '&', '->', { maxKeys: 0 }),
                       { '__proto__': null, 'a-': 'b', 'c-': 'd' });
assert.deepStrictEqual(qs.parse('a-->b&c-->d', '&', '->', { maxKeys: Infinity }),
                       { '__proto__': null, 'a-': 'b', 'c-': 'd' });
assert.deepStrictEqual(qs.parse('a-->b&c-->d', '&', '->', { maxKeys: NaN }),
                       { '__proto__': null, 'a-': 'b', 'c-': 'd' });
assert.deepStrictEqual(qs.parse('&a', '&', '->', { maxKeys: 1 }),
                       { __proto__: null });
assert.deepStrictEqual(qs.parse('a&&b', '&', '->', { maxKeys: 2 }),
                       { __proto__: null, a: '' });
assert.deepStrictEqual(qs.parse('a&&b', '&', '->', { maxKeys: 3 }),
                       { __proto__: null, a: '', b: '' });
assert.deepStrictEqual(
  qs.parse('a--x&' + 'z'.repeat(100_000), '&', '---', { maxKeys: 1 }),
  { '__proto__': null, 'a--x': '' },
);

// Duplicate keys, Unicode surrogate pairs, empty sep/eq, and long eq.
assert.deepStrictEqual(qs.parse('a-->b&a-->c', '&', '->'),
                       { '__proto__': null, 'a-': ['b', 'c'] });
assert.deepStrictEqual(qs.parse('a💡💡>b', '&', '💡>'),
                       { '__proto__': null, 'a💡': 'b' });
assert.deepStrictEqual(qs.parse('a\ud83d\ud83d\udca1b', '&', '\ud83d\udca1'),
                       { '__proto__': null, 'a\ud83d': 'b' });
assert.deepStrictEqual(qs.parse('a&&', '&&', []),
                       { '__proto__': null, '': 'a' });
assert.deepStrictEqual(qs.parse('&&a', '&&', []),
                       { '__proto__': null, '': ['', 'a'] });
assert.deepStrictEqual(qs.parse('&&', '&&', []),
                       { '__proto__': null, '': '' });
assert.deepStrictEqual(qs.parse('a+', '&&', []), { __proto__: null });
assert.deepStrictEqual(qs.parse('a+&&b+', '&&', []),
                       { '__proto__': null, '': 'a ' });

// An empty coerced separator discards the value after the last '+'.
assert.deepStrictEqual(qs.parse('a-->b', [], '->'),
                       { '__proto__': null, 'a-': '' });
assert.deepStrictEqual(qs.parse('a->b', [], '->'),
                       { __proto__: null, a: '' });
assert.deepStrictEqual(qs.parse('a->b+c', [], '->'),
                       { __proto__: null, a: 'b ' });
assert.deepStrictEqual(qs.parse('a===b+c', [], '==='),
                       { __proto__: null, a: 'b ' });
assert.deepStrictEqual(qs.parse('a->%€+%41', [], '->'),
                       { __proto__: null, a: '%\uFFFD ' });
assert.deepStrictEqual(qs.parse('a&', '&', []),
                       { '__proto__': null, '': 'a' });
assert.deepStrictEqual(qs.parse('ab', '&', 'abcd'),
                       { __proto__: null, ab: '' });

// Two-character eq edge cases handled by the single-pass fast path or fallback.
assert.deepStrictEqual(qs.parse('a->b', '-', '->'),
                       { '__proto__': null, 'a': '', '>b': '' });
assert.deepStrictEqual(qs.parse('a+>b', '>', '+>'),
                       { '__proto__': null, 'a ': '', 'b': '' });
assert.deepStrictEqual(qs.parse('a===b', '&', '=='),
                       { __proto__: null, a: '=b' });
assert.deepStrictEqual(qs.parse('===', '&', '=='),
                       { '__proto__': null, '': '=' });
assert.deepStrictEqual(qs.parse('a->', '&', '->'),
                       { __proto__: null, a: '' });
assert.deepStrictEqual(qs.parse('->', '&', '->'),
                       { '__proto__': null, '': '' });
assert.deepStrictEqual(
  qs.parse('a-->b&' + 'z'.repeat(100_000), '&', '->', { maxKeys: 1 }),
  { '__proto__': null, 'a-': 'b' },
);

// Pass custom decoder results through without inspecting their length.
assert.deepStrictEqual(
  qs.parse('a===b', '&', '===', {
    decodeURIComponent: (s) => (s === 'b' ? null : s),
  }),
  { __proto__: null, a: null },
);
