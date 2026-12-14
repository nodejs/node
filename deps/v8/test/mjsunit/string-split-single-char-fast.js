// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

// Test String.prototype.split single-char direct one-byte fast path.

// Basic no-match and match on SeqOneByteString.
assertEquals(['foo'], 'foo'.split('/'));
assertEquals([], 'foo'.split('/', 0));
assertEquals(['foo'], 'foo'.split('/', 1));
assertEquals(['foo'], 'foo'.split('/', undefined));
assertEquals(['a', 'b', 'c'], 'a/b/c'.split('/'));
assertEquals(['a', 'b'], 'a/b/c'.split('/', 2));
assertEquals([''], ''.split('/'));
assertEquals([], ''.split('/', 0));
assertEquals(['', ''], '/'.split('/'));
assertEquals(['', 'a'], '/a'.split('/'));
assertEquals(['a', ''], 'a/'.split('/'));

// Limits other than undefined and non-negative Smis.
assertEquals(['a', 'b', 'c'], 'a/b/c'.split('/', -1));
assertEquals(['a', 'b'], 'a/b/c'.split('/', 2.5));
assertEquals([], 'a/b/c'.split('/', 2 ** 32));
let valueOfCalls = 0;
assertEquals(['a'], 'a/b'.split('/', {valueOf() { valueOfCalls++; return 1; }}));
assertEquals(1, valueOfCalls);

// Boundary around inline scan threshold (32 chars). Use literals since
// String.prototype.repeat and concatenation create ConsStrings at these
// lengths.
const len32 = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';
const len33 = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';
const len32Last = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx/';
const len32First = '/xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';
const len33Last = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx/';
assertEquals([len32], len32.split('/'));
assertEquals([len33], len33.split('/'));
assertEquals(['xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx', ''], len32Last.split('/'));
assertEquals(['', 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx'], len32First.split('/'));
assertEquals(['xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx', ''], len33Last.split('/'));

// Multi-char and empty separator fallbacks.
assertEquals(['foo'], 'foo'.split('//'));
assertEquals(['f', 'o', 'o'], 'foo'.split(''));
assertEquals(['f', 'o'], 'foo'.split('', 2));

// Two-byte subject and separator fallbacks.
assertEquals(['abc\u1234def'], 'abc\u1234def'.split('/'));
assertEquals(['abc', 'def'], 'abc/def'.split('/'));
assertEquals(['abc\u1234', 'def'], 'abc\u1234/def'.split('/'));
assertEquals(['foo'], 'foo'.split('\u1234'));

// Cached ExternalOneByteString (16 chars, between
// kExternalStringMinOneByteCachedLength and the inline scan threshold).
const extNoMatch = createExternalizableString('foobarbazquxquux');
externalizeString(extNoMatch);
assertEquals(['foobarbazquxquux'], extNoMatch.split('/'));
assertEquals([], extNoMatch.split('/', 0));

const extMatch = createExternalizableString('foo/bar/baz/quux');
externalizeString(extMatch);
assertEquals(['foo', 'bar', 'baz', 'quux'], extMatch.split('/'));
assertEquals(['foo', 'bar'], extMatch.split('/', 2));

// Uncached ExternalOneByteString fallback.
const extUncached = createExternalizableString(
    '/x/x/x/x/x/x/x/x'.substring(0, kExternalStringMinOneByteCachedLength - 1));
externalizeString(extUncached);
assertEquals(extUncached.split(/\//), extUncached.split('/'));

// ExternalTwoByteString fallback.
const extTwoByte = createExternalizableTwoByteString('foo\u0100bar');
externalizeString(extTwoByte);
assertEquals(['foo\u0100bar'], extTwoByte.split('/'));

// ConsString and SlicedString fallbacks.
const cons = 'abcdefghij' + 'klmnopqrst';
assertEquals([cons], cons.split('/'));
const sliced = 'abcdefghijklmnopqrstuvwxyz'.slice(2, 20);
assertEquals([sliced], sliced.split('/'));

// Non-string receiver / non-string separator fallbacks.
assertEquals(['12345'], String.prototype.split.call(12345, '/'));
assertEquals(['12', '45'], String.prototype.split.call(12345, 3));
assertEquals(['foo'], 'foo'.split(undefined));
assertEquals(['a', 'b'], 'a/b'.split(/\//));
