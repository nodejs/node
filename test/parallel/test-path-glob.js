'use strict';

const common = require('../common');
const assert = require('assert');
const path = require('path');

const globs = {
  win32: [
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
    ['FOO\\BAR.JS', 'foo/bar.js', true], // Case-insensitive on every host
    ['FOO\\BAR.JS', 'f*/@(bar|baz).js', true],
    ['a\\FOO\\b', '**/foo/b', true],
    ['\\\\HOST\\Share\\FOO', '//host/share/foo', true],
    ['\u00c9', '\u00e9', common.hasIntl],
  ],
  posix: [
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
    ['FOO/BAR.JS', 'foo/bar.js', false], // Case-sensitive on every host
    ['FOO/BAR.JS', 'f*/*.js', false],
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
