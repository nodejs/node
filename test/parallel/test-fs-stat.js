// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

'use strict';
const common = require('../common');

const assert = require('assert');
const fs = require('fs');

fs.stat('.', common.mustSucceed(function(stats) {
  assert.ok(stats.mtime instanceof Date);
  assert.ok(Object.hasOwn(stats, 'blksize'));
  assert.ok(Object.hasOwn(stats, 'blocks'));
  // Confirm that we are not running in the context of the internal binding
  // layer.
  // Ref: https://github.com/nodejs/node/commit/463d6bac8b349acc462d345a6e298a76f7d06fb1
  assert.strictEqual(this, undefined);
}));

fs.lstat('.', common.mustSucceed(function(stats) {
  assert.ok(stats.mtime instanceof Date);
  // Confirm that we are not running in the context of the internal binding
  // layer.
  // Ref: https://github.com/nodejs/node/commit/463d6bac8b349acc462d345a6e298a76f7d06fb1
  assert.strictEqual(this, undefined);
}));

// fstat
fs.open('.', 'r', undefined, common.mustSucceed(function(fd) {
  assert.ok(fd);

  fs.fstat(-0, common.mustSucceed());

  fs.fstat(fd, common.mustSucceed(function(stats) {
    assert.ok(stats.mtime instanceof Date);
    fs.close(fd, assert.ifError);
    // Confirm that we are not running in the context of the internal binding
    // layer.
    // Ref: https://github.com/nodejs/node/commit/463d6bac8b349acc462d345a6e298a76f7d06fb1
    assert.strictEqual(this, undefined);
  }));

  // Confirm that we are not running in the context of the internal binding
  // layer.
  // Ref: https://github.com/nodejs/node/commit/463d6bac8b349acc462d345a6e298a76f7d06fb1
  assert.strictEqual(this, undefined);
}));

// fstatSync
fs.open('.', 'r', undefined, common.mustCall(function(err, fd) {
  const stats = fs.fstatSync(fd);
  assert.ok(stats.mtime instanceof Date);
  fs.close(fd, common.mustSucceed());
}));

fs.stat(__filename, common.mustSucceed((s) => {
  assert.strictEqual(s.isDirectory(), false);
  assert.strictEqual(s.isFile(), true);
  assert.strictEqual(s.isSocket(), false);
  assert.strictEqual(s.isBlockDevice(), false);
  assert.strictEqual(s.isCharacterDevice(), false);
  assert.strictEqual(s.isFIFO(), false);
  assert.strictEqual(s.isSymbolicLink(), false);

  [
    'dev', 'mode', 'nlink', 'uid',
    'gid', 'rdev', 'blksize', 'ino', 'size', 'blocks',
    'atime', 'mtime', 'ctime', 'birthtime',
    'atimeMs', 'mtimeMs', 'ctimeMs', 'birthtimeMs',
    'atimeNs', 'mtimeNs', 'ctimeNs', 'birthtimeNs',
  ].forEach(function(k) {
    assert.ok(k in s, `${k} should be in Stats`);
    assert.notStrictEqual(s[k], undefined, `${k} should not be undefined`);
    assert.notStrictEqual(s[k], null, `${k} should not be null`);
  });
  [
    'dev', 'mode', 'nlink', 'uid', 'gid', 'rdev', 'blksize', 'ino', 'size',
    'blocks', 'atimeMs', 'mtimeMs', 'ctimeMs', 'birthtimeMs',
  ].forEach((k) => {
    assert.ok(Object.hasOwn(s, k), `${k} should be an own property`);
    assert.strictEqual(typeof s[k], 'number', `${k} should be a number`);
  });
  ['atimeNs', 'mtimeNs', 'ctimeNs', 'birthtimeNs'].forEach((k) => {
    assert.ok(Object.hasOwn(s, k), `${k} should be an own property`);
    assert.strictEqual(typeof s[k], 'bigint', `${k} should be a bigint`);
  });
  ['atime', 'mtime', 'ctime', 'birthtime'].forEach((k) => {
    assert.ok(s[k] instanceof Date, `${k} should be a Date`);
  });
}));

['', false, null, undefined, {}, []].forEach((input) => {
  ['fstat', 'fstatSync'].forEach((fnName) => {
    assert.throws(
      () => fs[fnName](input),
      {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError'
      }
    );
  });
});

[false, 1, {}, [], null, undefined].forEach((input) => {
  assert.throws(
    () => fs.lstat(input, common.mustNotCall()),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    }
  );
  assert.throws(
    () => fs.lstatSync(input),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    }
  );
  assert.throws(
    () => fs.stat(input, common.mustNotCall()),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    }
  );
  assert.throws(
    () => fs.statSync(input),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    }
  );
});

// Should not throw an error
fs.stat(__filename, undefined, common.mustCall());

fs.open(__filename, 'r', undefined, common.mustCall((err, fd) => {
  // Should not throw an error
  fs.fstat(fd, undefined, common.mustCall());
}));

// Should not throw an error
fs.lstat(__filename, undefined, common.mustCall());

{
  // The fs.Stats constructor is not intended for public use.
  const illegalConstructor = {
    code: 'ERR_ILLEGAL_CONSTRUCTOR',
    name: 'TypeError',
  };
  assert.throws(() => fs.Stats(), { name: 'TypeError' });
  assert.throws(() => new fs.Stats(), illegalConstructor);
  assert.throws(() => new fs.Stats(0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 0), illegalConstructor);

  // The class remains exported so that instanceof checks keep working.
  assert(fs.statSync(__filename) instanceof fs.Stats);
  assert(fs.statSync(__filename, { bigint: true }) instanceof fs.Stats);
}

{
  // This test has an equivalent in ./test-fs-stat-bigint.js

  // Stats Date and Temporal.Instant properties are read-only getters and cached
  fs.stat(__filename, common.mustSucceed((s) => {
    for (const k of ['atime', 'mtime', 'ctime', 'birthtime']) {
      assert.ok(!Object.hasOwn(s, k));
      const desc = Object.getOwnPropertyDescriptor(fs.Stats.prototype, k);
      assert.strictEqual(typeof desc.get, 'function');
      assert.strictEqual(desc.set, undefined);
      assert.strictEqual(desc.enumerable, true);

      const date = s[k];
      assert.ok(date instanceof Date);
      assert.ok(!Object.hasOwn(s, k));
      assert.strictEqual(s[k], date);
      assert.throws(() => { s[k] = 2; }, { name: 'TypeError' });
      assert.strictEqual(s[k], date);
    }

    for (const k of ['atimeInstant', 'mtimeInstant', 'ctimeInstant', 'birthtimeInstant']) {
      assert.ok(!Object.hasOwn(s, k));
      const desc = Object.getOwnPropertyDescriptor(fs.Stats.prototype, k);
      assert.strictEqual(typeof desc.get, 'function');
      assert.strictEqual(desc.set, undefined);
      assert.strictEqual(desc.enumerable, true);
      assert.throws(() => { s[k] = 2; }, { name: 'TypeError' });

      if (common.hasTemporal) {
        const instant = s[k];
        assert.ok(instant instanceof globalThis.Temporal.Instant);
        assert.ok(!Object.hasOwn(s, k));
        assert.strictEqual(s[k], instant);
      }
    }
  }));
}

{
  assert.throws(
    () => fs.fstat(Symbol('test'), () => {}),
    {
      code: 'ERR_INVALID_ARG_TYPE',
    },
  );
}

{
  // Test toJSON() omits *Ns properties and converts bigint properties to number
  for (const bigint of [false, true]) {
    const stats = fs.statSync(__filename, { bigint });
    stats.customProp = 'hello';
    stats.customBigInt = 42n;
    const json = stats.toJSON();
    for (const k of ['atimeNs', 'mtimeNs', 'ctimeNs', 'birthtimeNs']) {
      assert.strictEqual(Object.hasOwn(json, k), false);
    }
    for (const k of [
      'dev', 'mode', 'nlink', 'uid', 'gid', 'rdev', 'blksize', 'ino', 'size',
      'blocks', 'atimeMs', 'mtimeMs', 'ctimeMs', 'birthtimeMs',
    ]) {
      assert.strictEqual(typeof json[k], 'number');
      assert.strictEqual(json[k], Number(stats[k]));
    }
    assert.strictEqual(json.customProp, 'hello');
    assert.strictEqual(json.customBigInt, 42);
    assert.deepStrictEqual(JSON.parse(JSON.stringify(stats)), json);
  }
}

{
  // Test that the throwIfNoEntry option works and returns undefined
  const opts = { throwIfNoEntry: false };
  assert.ok(!(fs.statSync('./wont_exists', opts)));
  fs.stat('./wont_exists', opts, common.mustSucceed((err, stats) => {
    assert.strictEqual(stats, undefined);
  }));
}
