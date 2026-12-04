'use strict';

// This tests that repeated CommonJS resolutions of the same file through
// resolve hooks registered via module.registerHooks() map the URL returned
// by the hooks back to the right filename, whether the hooks pass the default
// result through or redirect it, including filenames that are percent-encoded
// in their URLs.

require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { registerHooks } = require('module');
const tmpdir = require('../common/tmpdir');
const { pathToFileURL } = require('url');

tmpdir.refresh();
const original = tmpdir.resolve('original 100% #1.js');
const redirected = tmpdir.resolve('redirected 100% #2.js');
fs.writeFileSync(original, 'module.exports = "original";');
fs.writeFileSync(redirected, 'module.exports = "redirected";');
const originalURL = pathToFileURL(original).href;
const redirectedURL = pathToFileURL(redirected).href;

let redirect = false;
const urls = [];
const hook = registerHooks({
  resolve(specifier, context, nextResolve) {
    const result = nextResolve(specifier, context);
    urls.push(result.url);
    if (redirect && result.url === originalURL) {
      return { url: redirectedURL, shortCircuit: true };
    }
    return result;
  },
});

assert.strictEqual(require.resolve(original), original);
redirect = true;
assert.strictEqual(require.resolve(original), redirected);
redirect = false;
assert.strictEqual(require.resolve(original), original);
assert.deepStrictEqual(urls, [originalURL, originalURL, originalURL]);

// Requires from different parent directories each resolve the file again.
for (const name of ['a', 'b', 'c']) {
  const dir = tmpdir.resolve(name);
  fs.mkdirSync(dir);
  const parent = path.join(dir, 'parent.js');
  fs.writeFileSync(parent, `module.exports = require(${JSON.stringify(original)});`);
  redirect = name === 'b';
  assert.strictEqual(require(parent), redirect ? 'redirected' : 'original');
}

hook.deregister();
