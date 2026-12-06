'use strict';
require('../common');
const assert = require('assert');
const qs = require('querystring');

function check(actual, expected) {
  assert(!(actual instanceof Object));
  assert.deepStrictEqual(Object.keys(actual).sort(),
                         Object.keys(expected).sort());
  Object.keys(expected).forEach(function(key) {
    assert.deepStrictEqual(actual[key], expected[key]);
  });
}

check(qs.parse('foo=>bar&&bar=>baz', '&&', '=>'),
      { foo: 'bar', bar: 'baz' });

check(qs.stringify({ foo: 'bar', bar: 'baz' }, '&&', '=>'),
      'foo=>bar&&bar=>baz');

check(qs.parse('foo==>bar, bar==>baz', ', ', '==>'),
      { foo: 'bar', bar: 'baz' });

check(qs.stringify({ foo: 'bar', bar: 'baz' }, ', ', '==>'),
      'foo==>bar, bar==>baz');

// A failed prefix match can overlap the start of the separator.
check(qs.parse('a=--_b=2', '-_'), { a: '-', b: '2' });
check(qs.parse('a=---_b=2', '--_'), { a: '-', b: '2' });
check(qs.parse('a=--_b=2', '-_', '=', { maxKeys: 1 }), { a: '-' });

// A partial separator in field data is still subject to decoding.
check(qs.parse('a=++_b=2', '+_'), { a: ' ', b: '2' });
check(qs.parse('a=%2D%_b=2', '%_'), { a: '-', b: '2' });

check(qs.parse('foo-_bar', '-_', '-_'), { foo: '', bar: '' });
