'use strict';

// Tests below are not from WPT.

require('../common');
const assert = require('assert');
const fixtures = require('../common/fixtures');

const serialized = 'a=a&a=1&a=true&a=undefined&a=null&a=%EF%BF%BD' +
                   '&a=%EF%BF%BD&a=%F0%9F%98%80&a=%EF%BF%BD%EF%BF%BD' +
                   '&a=%5Bobject+Object%5D';
const values = ['a', 1, true, undefined, null, '\uD83D', '\uDE00',
                '\uD83D\uDE00', '\uDE00\uD83D', {}];
const normalizedValues = ['a', '1', 'true', 'undefined', 'null', '\uFFFD',
                          '\uFFFD', '\uD83D\uDE00', '\uFFFD\uFFFD',
                          '[object Object]'];

const m = new URL('http://example.org');
const ownSymbolsBeforeGetterAccess = Object.getOwnPropertySymbols(m);
const sp = m.searchParams;
assert.deepStrictEqual(Object.getOwnPropertySymbols(m), ownSymbolsBeforeGetterAccess);

assert(sp);
assert.strictEqual(sp.toString(), '');
assert.strictEqual(m.search, '');

assert(!sp.has('a'));
values.forEach((i) => sp.set('a', i));
assert(sp.has('a'));
assert.strictEqual(sp.get('a'), '[object Object]');
sp.delete('a');
assert(!sp.has('a'));

m.search = '';
assert.strictEqual(sp.toString(), '');

values.forEach((i) => sp.append('a', i));
assert(sp.has('a'));
assert.strictEqual(sp.getAll('a').length, values.length);
assert.strictEqual(sp.get('a'), 'a');

assert.strictEqual(sp.toString(), serialized);

assert.strictEqual(m.search, `?${serialized}`);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
assert.strictEqual(m.href, `http://example.org/?${serialized}`);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
assert.strictEqual(m.toString(), `http://example.org/?${serialized}`);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
assert.strictEqual(m.toJSON(), `http://example.org/?${serialized}`);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
m.href = 'http://example.org';
assert.strictEqual(m.href, 'http://example.org/');
assert.strictEqual(sp.size, 0);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
m.search = '';
assert.strictEqual(m.href, 'http://example.org/');
assert.strictEqual(sp.size, 0);

sp.delete('a');
values.forEach((i) => sp.append('a', i));
m.pathname = '/test';
assert.strictEqual(m.href, `http://example.org/test?${serialized}`);
m.pathname = '';

sp.delete('a');
values.forEach((i) => sp.append('a', i));
m.hash = '#test';
assert.strictEqual(m.href, `http://example.org/?${serialized}#test`);
m.hash = '';

assert.strictEqual(sp[Symbol.iterator], sp.entries);

let key, val;
let n = 0;
for ([key, val] of sp) {
  assert.strictEqual(key, 'a', n);
  assert.strictEqual(val, normalizedValues[n], n);
  n++;
}
n = 0;
for (key of sp.keys()) {
  assert.strictEqual(key, 'a', n);
  n++;
}
n = 0;
for (val of sp.values()) {
  assert.strictEqual(val, normalizedValues[n], n);
  n++;
}
n = 0;
sp.forEach(function(val, key, obj) {
  assert.strictEqual(this, undefined, n);
  assert.strictEqual(key, 'a', n);
  assert.strictEqual(val, normalizedValues[n], n);
  assert.strictEqual(obj, sp, n);
  n++;
});
sp.forEach(function() {
  assert.strictEqual(this, m);
}, m);

{
  const callbackErr = {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError'
  };
  assert.throws(() => sp.forEach(), callbackErr);
  assert.throws(() => sp.forEach(1), callbackErr);
}

m.search = '?a=a&b=b';
assert.strictEqual(sp.toString(), 'a=a&b=b');

const tests = require(fixtures.path('url-searchparams.js'));

for (const [input, expected, parsed] of tests) {
  if (input[0] !== '?') {
    const sp = new URLSearchParams(input);
    assert.strictEqual(String(sp), expected);
    assert.deepStrictEqual(Array.from(sp), parsed);

    m.search = input;
    assert.strictEqual(String(m.searchParams), expected);
    assert.deepStrictEqual(Array.from(m.searchParams), parsed);
  }

  {
    const sp = new URLSearchParams(`?${input}`);
    assert.strictEqual(String(sp), expected);
    assert.deepStrictEqual(Array.from(sp), parsed);

    m.search = `?${input}`;
    assert.strictEqual(String(m.searchParams), expected);
    assert.deepStrictEqual(Array.from(m.searchParams), parsed);
  }
}

// Setting `search` or `href` to a trailing `?` after a `searchParams`
// mutation that leaves the params empty must preserve the `?`.
{
  const u1 = new URL('https://example.org');
  u1.searchParams.delete('a');
  u1.search = '?';
  assert.strictEqual(u1.href, 'https://example.org/?');
  assert.strictEqual(u1.search, '');
  assert.strictEqual(u1.searchParams.size, 0);

  const u2 = new URL('https://example.org');
  u2.searchParams.delete('a');
  u2.href = 'https://example.org/?';
  assert.strictEqual(u2.href, 'https://example.org/?');
  assert.strictEqual(u2.search, '');
  assert.strictEqual(u2.searchParams.size, 0);

  const u3 = new URL('https://example.org/?a=1');
  u3.searchParams.delete('a');
  u3.search = '?';
  assert.strictEqual(u3.href, 'https://example.org/?');
  assert.strictEqual(u3.searchParams.size, 0);

  const u4 = new URL('https://example.org/?a=1');
  u4.searchParams.delete('a');
  u4.search = '?a=1';
  assert.strictEqual(u4.href, 'https://example.org/?a=1');
  assert.strictEqual(u4.searchParams.get('a'), '1');
}

// Non-search setters after mutating `searchParams` on a URL that already
// had a query must flush the pending `searchParams` changes.
{
  const u = new URL('https://example.org/old?a=1#old');
  u.searchParams.set('b', '2');
  u.pathname = '/new';
  assert.strictEqual(u.href, 'https://example.org/new?a=1&b=2#old');

  u.searchParams.delete('a');
  u.hash = '#new';
  assert.strictEqual(u.href, 'https://example.org/new?b=2#new');

  u.searchParams.delete('b');
  u.host = 'other.org:8080';
  assert.strictEqual(u.href, 'https://other.org:8080/new#new');
}

// Argument conversion mutating the associated URL must be observed by
// URLSearchParams methods (nodejs/node#68768).
{
  const url = new URL('https://example.org/?a=1');
  assert.strictEqual(url.searchParams.get({
    toString() {
      url.search = '?a=2&b=3';
      return 'a';
    },
  }), '2');
  assert.strictEqual(url.search, '?a=2&b=3');

  const urlAll = new URL('https://example.org/?a=1');
  assert.deepStrictEqual(urlAll.searchParams.getAll({
    toString() {
      urlAll.search = '?a=2&a=3';
      return 'a';
    },
  }), ['2', '3']);

  const urlHas = new URL('https://example.org/?a=1');
  assert.strictEqual(urlHas.searchParams.has({
    toString() {
      urlHas.search = '?a=2&b=3';
      return 'b';
    },
  }), true);

  const urlHasVal = new URL('https://example.org/?a=1');
  assert.strictEqual(urlHasVal.searchParams.has('a', {
    toString() {
      urlHasVal.search = '?a=2';
      return '2';
    },
  }), true);

  const urlDel = new URL('https://example.org/?a=1');
  urlDel.searchParams.delete({
    toString() {
      urlDel.search = '?a=2&b=3';
      return 'a';
    },
  });
  assert.strictEqual(urlDel.search, '?b=3');

  const urlDelVal = new URL('https://example.org/?a=1');
  urlDelVal.searchParams.delete('a', {
    toString() {
      urlDelVal.search = '?a=2&b=3';
      return '2';
    },
  });
  assert.strictEqual(urlDelVal.search, '?b=3');

  const urlSet = new URL('https://example.org/?a=1');
  urlSet.searchParams.set({
    toString() {
      urlSet.search = '?a=2&b=3';
      return 'a';
    },
  }, '9');
  assert.strictEqual(urlSet.search, '?a=9&b=3');

  const urlSetVal = new URL('https://example.org/?a=1');
  urlSetVal.searchParams.set('a', {
    toString() {
      urlSetVal.search = '?b=3';
      return '9';
    },
  });
  assert.strictEqual(urlSetVal.search, '?b=3&a=9');
}
