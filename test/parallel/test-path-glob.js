'use strict';

require('../common');
const assert = require('assert');
const path = require('path');

const globs = {
  win32: [
    ['a\\b', '{**/a,a/b}', true],
    ['a\\b\\c', '{a/b/c,a/**/b}', true],
    ['x\\a\\y\\b', '{**/a/b,a/**/b}', false],
    ['foo\\bar\\baz', 'foo\\[bcr]ar\\baz', true], // Matches 'bar' or 'car' in 'foo\\bar'
    ['foo\\bar\\baz', 'foo\\[!bcr]ar\\baz', false], // Matches anything except 'bar' or 'car' in 'foo\\bar'
    ['foo\\bar\\baz', 'foo\\[bc-r]ar\\baz', true], // Matches 'bar' or 'car' using range in 'foo\\bar'
    ['foo\\bar\\baz', 'foo\\*\\!bar\\*\\baz', false], // Matches anything with 'foo' and 'baz' but not 'bar' in between
    ['foo\\bar1\\baz', 'foo\\bar[0-9]\\baz', true], // Matches 'bar' followed by any digit in 'foo\\bar1'
    ['foo\\bar5\\baz', 'foo\\bar[0-9]\\baz', true], // Matches 'bar' followed by any digit in 'foo\\bar5'
    ['foo\\barx\\baz', 'foo\\bar[a-z]\\baz', true], // Matches 'bar' followed by any lowercase letter in 'foo\\barx'
    ['foo\\bar\\baz\\boo', 'foo\\[bc-r]ar\\baz\\*', true], // Matches 'bar' or 'car' in 'foo\\bar'
    ['foo\\bar\\baz', 'foo/**', true], // Matches anything in 'foo'
    ['foo\\bar\\baz', '*', false], // No match
    ['a\\b\\c\\d\\e', '**/a/b/c/**/d/**', true], // Globstar sections of different lengths
    ['x\\a\\b\\c\\d\\e', '**/a/b/c/**/d/**/e', true], // Globstar sections of different lengths
    ['a\\b\\c\\d', '**/a/b/c/**/d/**', false], // Trailing globstar needs a segment
  ],
  posix: [
    ['a/b', '{**/a,a/b}', true],
    ['a/b/c', '{a/b/c,a/**/b}', true],
    ['x/a/y/b', '{**/a/b,a/**/b}', false],
    ['foo/bar/baz', 'foo/[bcr]ar/baz', true], // Matches 'bar' or 'car' in 'foo/bar'
    ['foo/bar/baz', 'foo/[!bcr]ar/baz', false], // Matches anything except 'bar' or 'car' in 'foo/bar'
    ['foo/bar/baz', 'foo/[bc-r]ar/baz', true], // Matches 'bar' or 'car' using range in 'foo/bar'
    ['foo/bar/baz', 'foo/*/!bar/*/baz', false], // Matches anything with 'foo' and 'baz' but not 'bar' in between
    ['foo/bar1/baz', 'foo/bar[0-9]/baz', true], // Matches 'bar' followed by any digit in 'foo/bar1'
    ['foo/bar5/baz', 'foo/bar[0-9]/baz', true], // Matches 'bar' followed by any digit in 'foo/bar5'
    ['foo/barx/baz', 'foo/bar[a-z]/baz', true], // Matches 'bar' followed by any lowercase letter in 'foo/barx'
    ['foo/bar/baz/boo', 'foo/[bc-r]ar/baz/*', true], // Matches 'bar' or 'car' in 'foo/bar'
    ['foo/bar/baz', 'foo/**', true], // Matches anything in 'foo'
    ['foo/bar/baz', '*', false], // No match
    ['a/b/c/d/e', '**/a/b/c/**/d/**', true], // Globstar sections of different lengths
    ['x/a/b/c/d/e', '**/a/b/c/**/d/**/e', true], // Globstar sections of different lengths
    ['a/b/c/d', '**/a/b/c/**/d/**', false], // Trailing globstar needs a segment
  ],
};

// Matchers for the same pattern must not be shared across path platforms.
assert.strictEqual(path.posix.matchesGlob('platform-cache/file', 'platform-cache/**'), true);
assert.strictEqual(path.win32.matchesGlob('platform-cache\\file', 'platform-cache/**'), true);

for (const [platform, platformGlobs] of Object.entries(globs)) {
  for (const [pathStr, glob, expected] of platformGlobs) {
    const actual = path[platform].matchesGlob(pathStr, glob);
    assert.strictEqual(actual, expected, `Expected ${pathStr} to ` + (expected ? '' : 'not ') + `match ${glob} on ${platform}`);
  }
}

// Test for non-string input
assert.throws(() => path.matchesGlob(123, 'foo/bar/baz'), /.*must be of type string.*/);
assert.throws(() => path.matchesGlob('foo/bar/baz', 123), /.*must be of type string.*/);
